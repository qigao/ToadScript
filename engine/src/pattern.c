/**
 * @file pattern.c
 * @brief Destructuring pattern evaluation, suspension, and parameter binding
 */

#include <toad/engine.h>
#include <toad/detail/grammar_gen.h>
#include "internal.h"
#include "var_inline.h"
#include <toad/class.h>
#include <stdlib.h>
#include <string.h>

/* Save only the active path. The source snapshot is immutable, so walking
 * back down to a default needs no borrowed container pointers and does not
 * repeat earlier bindings or evaluate any expressions a second time. */
static int suspend_pattern(toad_pattern_cursor_t *cursor, toad_node_t *target, size_t depth) {
    if (depth > cursor->capacity) {
        size_t bytes;
        if (!toad_size_mul(depth, sizeof(*cursor->path), &bytes)) goto failed;
        pattern_position_t *path = realloc(cursor->path, bytes);
        if (!path) goto failed;
        memset(path + cursor->capacity, 0, (depth - cursor->capacity) * sizeof(*path));
        cursor->path = path;
        cursor->capacity = depth;
    }
    cursor->missing = target;
    return 0;
failed:
    throw_error(cursor->state.env, target, "Cannot retain destructuring position");
    return 0;
}

static const toad_type_t *pattern_field(const toad_type_t *type, const char *key) {
    if (!type || type->kind != TOAD_TYPE_RECORD || !key) return NULL;
    for (const toad_type_t *field = type->children; field; field = field->next)
        if (field->key && !strcmp(field->key, key)) return field;
    return NULL;
}

/* An assignment stages independent values. Defaults can have side effects,
 * and an earlier target can replace the source of a later target. */
static int pattern_target(pattern_state_t *state, const toad_node_t *target, const char *name,
                          toad_value_t value, const toad_type_t *type) {
    toad_env_t *env = state->env;
    if (!state->assign) {
        toad_env_t *owner = state->owner;
        if (type && target->type == TOAD_NODE_ASSIGNMENT &&
            !toad_check_value(type, value, env, target, name)) return 0;
        if (!toad_env_bind_local(owner, name, value, state->constant, TOAD_BIND_STORE)) {
            if (!owner->aborted) throw_error(env, target, "Cannot redeclare constant '%s'", name);
            return 0;
        }
        /* A binding without a default sees null on exhaustion or when an
         * optional field is absent. Preserve that same union on later writes. */
        if (type && type->optional == 1 && target->type == TOAD_NODE_VARIABLE) {
            toad_type_t absent = {.kind = TOAD_TYPE_NAME, .name = "null"};
            toad_type_t present = *type;
            present.optional = 0;
            present.next = &absent;
            toad_type_t projected = {.kind = TOAD_TYPE_UNION, .name = "union", .children = &present};
            return toad_env_annotate(owner, name, &projected);
        }
        return !type || toad_env_annotate(owner, name, type);
    }
    toad_var_entry_t *slot = toad_binding_slot(toad_env_find_binding(env, name, NULL));
    if (slot && slot->uninitialized) {
        throw_error(env, target, "Cannot assign '%s' before initialization", name);
        return 0;
    }
    if (slot && slot->is_constant) {
        throw_error(env, target, "Cannot reassign constant '%s'", name);
        return 0;
    }
    if (slot && slot->contract && !toad_check_value(slot->contract, value, env, target, name))
        return 0;
    if (state->count == state->capacity) {
        size_t capacity = 4, size;
        if ((state->capacity && !toad_size_mul(state->capacity, 2, &capacity)) ||
            !toad_size_mul(capacity, sizeof(*state->writes), &size)) goto failed;
        pattern_write_t *writes = realloc(state->writes, size);
        if (!writes) goto failed;
        state->writes = writes;
        state->capacity = capacity;
    }
    pattern_write_t *write = &state->writes[state->count];
    if (toad_value_copy_to_env(toad_value_borrow(value), env, &write->value) != 0) return 0;
    write->name = name;
    ++state->count;
    return 1;
failed:
    throw_error(env, target, "Cannot allocate destructuring targets");
    return 0;
}

static int apply_pattern(toad_node_t *target, toad_value_t rhs, pattern_state_t *state,
                         const toad_type_t *type, int present, size_t depth);

static void close_pattern_stream(pattern_stream_t *stream, toad_env_t *env) {
    toad_value_destroy(&stream->item);
    eval_iterator_close(&stream->iterator, env);
}

/* A rest binding takes the remainder only. Ignore the return value at
 * exhaustion, even when the iterator returns a non-null object. */
static int collect_pattern_rest(pattern_stream_t *stream, const toad_node_t *site, toad_env_t *env) {
    stream->item = toad_val_list_empty();
    toad_gc_window_t window = toad_gc_begin(env);
    while (!env->aborted && env->flow == toad_FLOW_NORMAL) {
        toad_gc_iteration(&window);
        toad_value_t value;
        int rc = eval_iterator_next(&stream->iterator, &value, env);
        if (rc <= 0) {
            toad_value_destroy(&value);
            return rc == 0;
        }
        int ok = eval_loop_tick(env) && toad_list_push(&stream->item, value) == 0;
        toad_value_destroy(&value);
        if (!ok) {
            if (!env->aborted && env->flow == toad_FLOW_NORMAL)
                throw_error(env, site, "Cannot collect destructuring rest");
            return 0;
        }
    }
    return 0;
}

/* On the synchronous path the iterator stays on the stack. Only a nested
 * default that suspends needs to retain the active iterator and current
 * element. Moving them into the cursor also transfers the close obligation. */
static int apply_iterable_pattern(toad_node_t *target, toad_value_t rhs, pattern_state_t *state,
                                  const toad_type_t *type, size_t depth) {
    toad_env_t *env = state->env;
    toad_pattern_cursor_t *cursor = state->cursor;
    pattern_stream_t stream = {0};
    size_t index = 0;
    int resume = cursor && cursor->missing;
    int ok = 0;
    if (resume) {
        pattern_position_t *pos = &cursor->path[depth];
        if (!pos->stream) {
            throw_error(env, target, "Missing suspended destructuring iterator");
            return 0;
        }
        index = pos->index;
        stream = *pos->stream;
        free(pos->stream);
        pos->stream = NULL;
    } else if (!eval_iterator_init(&stream.iterator, toad_value_borrow(rhs), 1, target, env)) {
        goto done;
    }
    type = toad_active_type(type, rhs, env);
    const toad_type_t *element = type && rhs.type == TOAD_VAL_COROUTINE ? type->children : NULL;
    toad_type_t item = {0};
    if (element) {
        item = *element;
        item.next = NULL; /* The return and next argument types do not belong to the projection. */
    } else if (type && rhs.type == TOAD_VAL_STRING && type->name && !strcmp(type->name, "string")) {
        item = (toad_type_t){.kind = TOAD_TYPE_NAME, .name = "string"};
        element = &item;
    }
    toad_type_t rest = {.kind = TOAD_TYPE_ARRAY, .name = "Array", .children = &item};
    for (; index < target->data.vector.count; ++index) {
        toad_node_t *el = target->data.vector.elements[index];
        int spread = el->type == TOAD_NODE_SPREAD;
        if (!resume) {
            if (spread) {
                if (!collect_pattern_rest(&stream, target, env)) goto done;
                stream.present = 1;
            } else {
                int rc = eval_iterator_next(&stream.iterator, &stream.item, env);
                if (rc < 0 || (rc > 0 && !eval_loop_tick(env))) goto done;
                stream.present = rc > 0;
                if (!stream.present) {
                    toad_value_destroy(&stream.item);
                    stream.item = (toad_value_t){.type = TOAD_VAL_NULL};
                }
            }
        }
        resume = 0;
        item.optional = !spread;
        const toad_type_t *contract = element ? (spread ? &rest : &item) : NULL;
        if (el->type != TOAD_NODE_NULL &&
            !apply_pattern(el, toad_value_borrow(stream.item), state, contract, stream.present, depth + 1)) {
            if (cursor && cursor->missing && !env->aborted && env->flow == toad_FLOW_NORMAL) {
                pattern_stream_t *saved = malloc(sizeof(*saved));
                if (!saved) {
                    throw_error(env, target, "Cannot retain destructuring iterator");
                    goto done;
                }
                *saved = stream;
                cursor->path[depth] = (pattern_position_t){.index = index, .stream = saved};
                return 0;
            }
            goto done;
        }
        toad_value_destroy(&stream.item);
        stream.item = (toad_value_t){.type = TOAD_VAL_NULL};
    }
    ok = 1;
done:
    close_pattern_stream(&stream, env);
    return ok && !env->aborted && env->flow == toad_FLOW_NORMAL;
}

static int apply_pattern(toad_node_t *target, toad_value_t rhs, pattern_state_t *state,
                         const toad_type_t *type, int present, size_t depth) {
    toad_env_t *env = state->env;
    toad_pattern_cursor_t *cursor = state->cursor;
    if (!target || !env || env->aborted || env->flow != toad_FLOW_NORMAL) return 0;
    if (target->type == TOAD_NODE_SPREAD)
        return apply_pattern(target->data.spread.child, rhs, state, type, present, depth);
    if (target->type == TOAD_NODE_VARIABLE)
        return pattern_target(state, target, target->data.variable.name, rhs, type);
    if (target->type == TOAD_NODE_ASSIGNMENT) {
        const char *name = target->data.assignment.name;
        if (present) return pattern_target(state, target, name, rhs, type);
        if (cursor) {
            if (!cursor->missing) return suspend_pattern(cursor, target, depth);
            if (cursor->missing != target) {
                throw_error(env, target, "Destructuring position changed during suspension");
                return 0;
            }
            cursor->missing = NULL;
            return pattern_target(state, target, name, toad_value_borrow(*cursor->input), type);
        }
        toad_value_t value = toad_env_eval_node(target->data.assignment.value, env);
        int ok = !env->aborted && env->flow == toad_FLOW_NORMAL &&
                 pattern_target(state, target, name, toad_value_borrow(value), type);
        toad_value_destroy(&value);
        return ok;
    }
    if (target->type == TOAD_NODE_VECTOR) {
        int list = rhs.type == TOAD_VAL_LIST;
        if (rhs.type == TOAD_VAL_COROUTINE || rhs.type == TOAD_VAL_STRING ||
            rhs.type == TOAD_VAL_SET || rhs.type == TOAD_VAL_TYPED_ARRAY)
            return apply_iterable_pattern(target, rhs, state, type, depth);
        if (!list && rhs.type != TOAD_VAL_VECTOR) {
            throw_error(env, target, "Array destructuring requires a synchronous sequence");
            return 0;
        }
        size_t length = list ? rhs.data.list.count : rhs.data.vector.size;
        type = toad_active_type(type, rhs, state->env);
        const toad_type_t *item_type = type ? type->children : NULL;
        size_t start = 0;
        if (cursor && cursor->missing) {
            start = cursor->path[depth].index;
            item_type = cursor->path[depth].element;
        }
        for (size_t i = start; i < target->data.vector.count; ++i) {
            toad_node_t *el = target->data.vector.elements[i];
            if (el->type == TOAD_NODE_SPREAD) {
                size_t n = i < length ? length - i : 0;
                toad_value_t rest = list
                    ? toad_val_list_ex(n ? rhs.data.list.items + i : NULL, n, 0)
                    : toad_val_vec(n ? rhs.data.vector.data + i : NULL, n);
                toad_type_t tail = {.kind = TOAD_TYPE_TUPLE, .name = "tuple",
                                    .children = (toad_type_t *)item_type};
                const toad_type_t *rest_type = type;
                if (type && type->kind == TOAD_TYPE_TUPLE) {
                    tail.result = type->result;
                    rest_type = !item_type && type->result ? type->result : &tail;
                }
                return apply_pattern(el, toad_value_borrow(rest), state, rest_type, 1, depth + 1);
            }
            if (el->type != TOAD_NODE_NULL) {
                toad_value_t value = {.type = TOAD_VAL_NULL};
                if (i < length)
                    value = list ? toad_list_get(&rhs, i) : toad_val_num(rhs.data.vector.data[i]);
                const toad_type_t *element = item_type ? item_type : toad_tuple_tail(type);
                value = toad_restore_packed_integer(element, value, env);
                if (!apply_pattern(el, value, state, element, i < length, depth + 1)) {
                    if (cursor && cursor->missing)
                        cursor->path[depth] = (pattern_position_t){.index = i, .element = item_type};
                    return 0;
                }
            }
            if (item_type && type->kind == TOAD_TYPE_TUPLE) item_type = item_type->next;
        }
        return 1;
    }
    if (target->type == TOAD_NODE_MAP_LITERAL) {
        if (!toad_value_is_object_like(&rhs)) {
            throw_error(env, target, "Object destructuring requires a map or object");
            return 0;
        }
        type = toad_active_type(type, rhs, state->env);
        toad_node_t *rest = NULL;
        size_t start = cursor && cursor->missing ? cursor->path[depth].index : 0;
        for (size_t i = start; i < target->data.map_literal.count; ++i) {
            const char *key = target->data.map_literal.keys[i];
            toad_node_t *child = target->data.map_literal.values[i];
            if (!key) {
                rest = child;
                continue;
            }
            const toad_value_t *slot = toad_map_get_ptr(&rhs, key);
            toad_value_t value = slot ? toad_value_borrow(*slot)
                                      : (toad_value_t){.type = TOAD_VAL_NULL};
            if (!apply_pattern(child, value, state, pattern_field(type, key), slot != NULL, depth + 1)) {
                if (cursor && cursor->missing) cursor->path[depth] = (pattern_position_t){.index = i};
                return 0;
            }
        }
        if (!rest) return 1;
        toad_value_t remaining = toad_val_map();
        toad_map_iter_t it = toad_map_iter_begin(&rhs);
        const char *key;
        toad_value_t value;
        while (toad_map_iter_next(&it, &key, &value)) {
            if (!toad_pattern_selects_key(target, key) && toad_map_set(&remaining, key, value) != 0) {
                toad_value_destroy(&remaining);
                throw_error(env, rest, "Cannot allocate object rest value");
                return 0;
            }
        }
        /* Rest keeps optional fields even when their current values are
         * absent. pattern_target copies the projection before it escapes. */
        toad_type_t projection = {.kind = TOAD_TYPE_RECORD, .name = "object"};
        toad_type_t *fields = NULL;
        int typed = type && type->kind == TOAD_TYPE_RECORD;
        if (typed && type->children) {
            size_t count = 0, bytes;
            for (const toad_type_t *p = type->children; p; p = p->next) ++count;
            if (!toad_size_mul(count, sizeof(*fields), &bytes) || !(fields = malloc(bytes))) {
                toad_value_destroy(&remaining);
                throw_error(env, rest, "Cannot allocate object rest type");
                return 0;
            }
            toad_type_t **tail = &projection.children;
            size_t index = 0;
            for (const toad_type_t *p = type->children; p; p = p->next) {
                if (toad_pattern_selects_key(target, p->key)) continue;
                fields[index] = *p;
                *tail = &fields[index++];
                tail = &(*tail)->next;
            }
            *tail = NULL;
        }
        int ok = apply_pattern(rest, toad_value_borrow(remaining), state,
                               typed ? &projection : NULL, 1, depth + 1);
        free(fields);
        toad_value_destroy(&remaining);
        return ok;
    }
    throw_error(env, target, "Invalid destructuring target");
    return 0;
}

void eval_destructure(toad_node_t *target, toad_value_t rhs, toad_env_t *env, int is_constant) {
    pattern_state_t state = {.env = env, .owner = env, .constant = is_constant};
    apply_pattern(target, rhs, &state, NULL, 1, 0);
}

static int begin_pattern(pattern_state_t *state, const toad_node_t *node,
                         toad_env_t *env, toad_value_t *rhs) {
    if (node->annotation && !toad_check_value(node->annotation, *rhs, env, node, "Destructuring"))
        return 0;
    int decl = node->data.destructuring.declaration;
    toad_env_t *owner = decl == toad_TOKEN_VAR ? toad_env_function_scope(env) : env;
    if (!eval_preserve_borrowed(rhs, env)) return 0;
    *state = (pattern_state_t){.env = env, .owner = owner, .assign = !decl,
                               .constant = node->data.destructuring.is_constant};
    return 1;
}

static void run_pattern(pattern_state_t *state, const toad_node_t *node, toad_value_t rhs) {
    toad_env_t *env = state->env;
    if (apply_pattern(node->data.destructuring.targets, rhs, state, node->annotation, 1, 0)) {
        for (size_t i = 0; i < state->count; ++i) {
            pattern_write_t *write = &state->writes[i];
            if (!toad_env_assign(env, write->name, toad_value_borrow(write->value))) {
                if (!env->aborted && env->flow == toad_FLOW_NORMAL)
                    throw_error(env, node, "Cannot assign '%s'", write->name);
                break;
            }
        }
    }
    if (state->owner != env && state->owner->aborted) {
        env->aborted = 1;
        memcpy(env->error_msg, state->owner->error_msg, sizeof(env->error_msg));
    }
}

static void release_pattern_writes(pattern_state_t *state) {
    for (size_t i = 0; i < state->count; ++i) toad_value_destroy(&state->writes[i].value);
    free(state->writes);
}

toad_value_t eval_store_pattern(const toad_node_t *node, toad_env_t *env, toad_value_t rhs) {
    pattern_state_t state;
    if (!begin_pattern(&state, node, env, &rhs)) {
        toad_value_destroy(&rhs);
        return toad_val_num(0);
    }
    run_pattern(&state, node, rhs);
    release_pattern_writes(&state);
    return rhs;
}

const toad_node_t *eval_resume_pattern(toad_pattern_cursor_t **cursor, const toad_node_t *node,
                                      toad_env_t *env, toad_value_t *slot) {
    toad_pattern_cursor_t *p = *cursor;
    if (!p) {
        p = calloc(1, sizeof(*p));
        if (!p) {
            throw_error(env, node, "Cannot retain destructuring state");
            return NULL;
        }
        *cursor = p;
        if (!begin_pattern(&p->state, node, env, slot)) return NULL;
        p->state.cursor = p;
        p->rhs = *slot;
        *slot = (toad_value_t){.type = TOAD_VAL_NULL};
    }
    p->input = slot;
    run_pattern(&p->state, node, p->rhs);
    p->input = NULL;
    toad_value_destroy(slot);
    if (env->aborted || env->flow != toad_FLOW_NORMAL) return NULL;
    if (p->missing) return p->missing->data.assignment.value;
    *slot = p->rhs;
    p->rhs = (toad_value_t){.type = TOAD_VAL_NULL};
    return NULL;
}

void eval_release_pattern(toad_pattern_cursor_t *cursor, toad_env_t *env) {
    for (size_t depth = cursor->capacity; depth; --depth) {
        pattern_stream_t *stream = cursor->path[depth - 1].stream;
        if (!stream) continue;
        close_pattern_stream(stream, env);
        free(stream);
    }
    release_pattern_writes(&cursor->state);
    toad_value_destroy(&cursor->rhs);
    free(cursor->path);
    free(cursor);
}

void eval_destructure_param(toad_node_t *target, toad_value_t rhs, toad_env_t *env,
                            const toad_type_t *contract) {
    pattern_state_t state = {.env = env, .owner = env};
    apply_pattern(target, rhs, &state, contract, 1, 0);
}
