/**
 * @file gc.c
 * @brief Closure-cycle garbage collection, retained-bytes accounting, and deep value release
 */

#include <toad/engine.h>
#include <toad/detail/grammar_gen.h>
#include "internal.h"
#include "var_inline.h"
#include <toad/class.h>
#include <cstl.h>
#include <stdlib.h>
#include <string.h>

/* Short-lived scalar frames normally never spill. Once the inline entries
 * fill, use the same CSTL hash implementation as the environment. Linear
 * deduplication across a large collection made every quota check quadratic. */

typedef struct {
    toad_ptr_set_t cells, generators, lists, maps;
    const mem_pool_t *owner_arena;
    toad_value_t *pending;
    size_t count, capacity;
} toad_measure_t;

static int ptr_set_mark_seen(toad_ptr_set_t *set, void *ptr) {
    if (!ptr || set->failed) return 0;
    for (unsigned i = 0; i < set->count; ++i)
        if (set->first[i] == ptr) return 0;
    if (set->count < TOAD_INLINE_IDENTITIES) {
        set->first[set->count++] = ptr;
        return 1;
    }
    if (!set->more) {
        hash_set_t *more = calloc(1, sizeof(*more));
        if (!more || hash_set_init_bytes(more, sizeof(ptr), _Alignof(void *), SIZE_MAX,
                                         hash_bytes, hash_key_equal, NULL) != STL_OK) {
            free(more);
            set->failed = 1;
            return 0;
        }
        set->more = more;
    }
    if (hash_set_contains(set->more, &ptr)) return 0;
    if (hash_set_add(set->more, &ptr) != STL_OK) {
        set->failed = 1;
        return 0;
    }
    return 1;
}

static void ptr_set_destroy(toad_ptr_set_t *set) {
    if (!set->more) return;
    hash_set_destroy(set->more);
    free(set->more);
}

void toad_release_state_destroy(toad_release_state_t *state) {
    ptr_set_destroy(&state->lists);
    ptr_set_destroy(&state->maps);
    ptr_set_destroy(&state->classes);
    ptr_set_destroy(&state->instances);
}



static int sweep_candidate(toad_env_t *scope, toad_env_t *root, uintptr_t tid) {
    return scope && scope->vars && scope->closure_root == root &&
           scope->closure_owner_tid == tid && ((toad_var_table_t *)scope->vars)->sweeping;
}

static void mark_scope(toad_env_t *scope, toad_env_t **pending) {
    toad_var_table_t *vars = scope->vars;
    if (vars->marked) return;
    vars->marked = 1;
    vars->pending = *pending;
    *pending = scope;
}

static void visit_scope_ref(toad_env_t *target, toad_env_t *root, uintptr_t tid,
                            toad_env_t **pending) {
    if (!sweep_candidate(target, root, tid)) return;
    toad_var_table_t *vars = target->vars;
    if (pending) mark_scope(target, pending);
    else if (vars->trial_refs) --vars->trial_refs;
}

/* Containers are copied by value. Only owned reference slots contribute a
 * reference. At the traversal limit leave deeper references external, as
 * with opaque host values. */
static void visit_capture_value(toad_value_t *value, toad_env_t *root, uintptr_t tid,
                                toad_env_t **pending, unsigned depth) {
    if (!value || value->ownership != TOAD_VALUE_OWNED || depth > 64u) return;
    if (value->type == TOAD_VAL_FUNCTION || toad_is_oop_value(value->type)) {
        toad_env_t *target;
        if (value->type == TOAD_VAL_FUNCTION) target = value->data.function.closure_env;
        else {
            if (!value->storage) return;
            memcpy(&target, mem_buffer_const_data(value->storage), sizeof(target));
        }
        visit_scope_ref(target, root, tid, pending);
    } else if (value->type == TOAD_VAL_COROUTINE) {
        toad_coroutine_t *g = value->data.coroutine.coro;
        if (g) visit_scope_ref(g->env, root, tid, pending);
    } else if (value->type == TOAD_VAL_LIST || value->type == TOAD_VAL_SET) {
        for (size_t i = 0; i < value->data.list.count; ++i)
            visit_capture_value(&value->data.list.items[i], root, tid, pending, depth + 1);
    } else if (toad_value_is_object_like(value)) {
        toad_map_iter_t it = toad_map_iter_begin(value);
        const char *key;
        while (toad_map_iter_next(&it, &key, NULL))
            visit_capture_value(toad_map_get_ptr(value, key), root, tid, pending, depth + 1);
    }
}

typedef struct {
    toad_env_t *root;
    uintptr_t tid;
    toad_env_t **pending;
} capture_visitor_t;

static void visit_field_capture(toad_value_t *value, void *context) {
    capture_visitor_t *visitor = context;
    visit_capture_value(value, visitor->root, visitor->tid, visitor->pending, 0);
}

static void visit_object_fields(toad_value_t object, toad_instance_field_visitor_t visitor, void *ctx) {
    if (object.type == TOAD_VAL_CLASS) {
        toad_class_t *klass = object.data.class_val.klass;
        toad_class_foreach_static_field(klass, visitor, ctx);
        for (size_t i = 0; i < klass->instance_field_count; ++i)
            if (klass->instance_field_has_default[i])
                visitor(&klass->instance_field_defaults[i], ctx);
    } else {
        toad_instance_foreach_field(object.data.instance_val.instance, visitor, ctx);
    }
}

static void reset_cell_trials(toad_var_table_t *vars) {
    if (!vars) return;
    for (size_t i = 0, end = var_capacity(vars); i < end; ++i) {
        const toad_var_entry_t *entry = var_at(vars, i);
        if (entry && entry->cell) entry->cell->trial_refs = entry->cell->refs;
    }
}

static void visit_capture_edges(toad_env_t *scope, toad_env_t *root, uintptr_t tid,
                                toad_env_t **pending) {
    toad_var_table_t *vars = scope->vars;
    if (vars->generator) {
        /* The definition is retained once at call entry. Each suspended
         * block has its own variable table. The active pointer is an alias. */
        visit_scope_ref(scope->parent, root, tid, pending);
        for (toad_coro_frame_t *b = vars->generator->frames; b; b = b->next) {
            toad_generator_frame_t *f = (toad_generator_frame_t *)b;
            if (f->scope && f->scope->vars) visit_capture_edges(f->scope, root, tid, pending);
            visit_capture_value(&f->iterator.collection, root, tid, pending, 0);
            visit_capture_value(&f->pending, root, tid, pending, 0);
            if (f->pattern) {
                visit_capture_value(&f->pattern->rhs, root, tid, pending, 0);
                for (size_t i = 0; i < f->pattern->capacity; ++i) {
                    pattern_stream_t *stream = f->pattern->path[i].stream;
                    if (!stream) continue;
                    visit_capture_value(&stream->iterator.collection, root, tid, pending, 0);
                    visit_capture_value(&stream->item, root, tid, pending, 0);
                }
                for (size_t i = 0; i < f->pattern->state.count; ++i)
                    visit_capture_value(&f->pattern->state.writes[i].value, root, tid, pending, 0);
            }
            if (f->expression) {
                for (size_t i = 0; i < f->expression->ready; ++i)
                    visit_capture_value(&f->expression->slots[i].value, root, tid, pending, 0);
                toad_write_path_t *write = f->expression->write;
                if (write && write->steps)
                    for (size_t i = 0; i < write->count; ++i)
                        visit_capture_value(&write->steps[i].snapshot, root, tid, pending, 0);
            }
        }
    }
    if (vars->object) {
        capture_visitor_t visitor = {root, tid, pending};
        visit_object_fields(*vars->object, visit_field_capture, &visitor);
    }
    if (vars->owner_class)
        visit_capture_value(vars->owner_class, root, tid, pending, 0);
    for (size_t i = 0, end = var_capacity(vars); i < end; ++i) {
        toad_var_entry_t *entry = (toad_var_entry_t *)var_at(vars, i);
        if (!entry) continue;
        if (entry->cell) {
            toad_cell_t *cell = entry->cell;
            if (pending) {
                if (cell->trial_refs) continue;
                cell->trial_refs = 1;
            } else if (--cell->trial_refs) continue;
            entry = &cell->binding;
        }
        if (!entry->is_borrowed)
            visit_capture_value(&entry->value, root, tid, pending, 0);
    }
}

/* Only allocations newer than the caller's checkpoint are candidates.
 * An outer expression may still have borrowed, unpublished temporaries.
 * The newest-first list lets nested loops skip all older snapshots. */
static int newer_snapshot(toad_env_t *s, uint64_t before) {
    return s && s->vars && ((toad_var_table_t *)s->vars)->serial > before;
}

static void sweep_snapshots(toad_env_t *root, toad_gc_window_t *window) {
    if (!root || !root->vars) return;
    uintptr_t tid = toad_current_tid();
    uint64_t before = window ? window->before : 0;
    toad_env_t *swept = NULL, *pending = NULL;
    toad_closure_chain_acquire();
    if (window) {
        uint64_t serial = ((toad_var_table_t *)root->vars)->serial;
        if (serial - window->checked < window->threshold) {
            toad_closure_chain_release();
            return;
        }
        window->checked = serial;
    }
    for (toad_env_t *s = root->next_closure; newer_snapshot(s, before); s = s->next_closure) {
        if (s->closure_owner_tid != tid) continue;
        toad_var_table_t *vars = s->vars;
        vars->sweeping = 1;
        vars->marked = 0;
        vars->trial_refs = s->ref_count > 1 ? (size_t)s->ref_count - 1 : 0;
        if (vars->object)
            vars->trial_refs += mem_buffer_ref_count(vars->object->storage) - 1u;
        reset_cell_trials(vars);
        if (vars->generator) {
            vars->trial_refs += (size_t)(vars->generator->ref_count - 1);
            for (toad_coro_frame_t *b = vars->generator->frames; b; b = b->next) {
                toad_env_t *scope = ((toad_generator_frame_t *)b)->scope;
                if (scope) reset_cell_trials(scope->vars);
            }
        }
    }
    for (toad_env_t *s = root->next_closure; newer_snapshot(s, before); s = s->next_closure)
        if (sweep_candidate(s, root, tid)) visit_capture_edges(s, root, tid, NULL);
    for (toad_env_t *s = root->next_closure; newer_snapshot(s, before); s = s->next_closure)
        if (sweep_candidate(s, root, tid) && ((toad_var_table_t *)s->vars)->trial_refs)
            mark_scope(s, &pending);
    while (pending) {
        toad_env_t *scope = pending;
        toad_var_table_t *vars = scope->vars;
        pending = vars->pending;
        vars->pending = NULL;
        visit_capture_edges(scope, root, tid, &pending);
    }
    uint64_t live = 0;
    toad_env_t **link = &root->next_closure;
    while (newer_snapshot(*link, before)) {
        toad_env_t *scope = *link;
        toad_var_table_t *vars = scope->vars;
        if (vars->sweeping && !vars->marked) {
            *link = scope->next_closure;
            scope->next_closure = swept;
            swept = scope;
        } else {
            if (vars->sweeping) ++live;
            link = &scope->next_closure;
        }
        vars->sweeping = 0;
    }
    toad_closure_chain_release();

    /* A growing collection of live callbacks should take linear total mark
     * work. Wait for at least as many allocations as survived this pass. */
    if (window) window->threshold = live > TOAD_GC_BATCH ? live : TOAD_GC_BATCH;
    if (swept) {
        toad_env_free(swept);
        free(swept);
    }
}

void toad_env_sweep_closures(toad_env_t *root) {
    sweep_snapshots(root, NULL);
}

toad_gc_window_t toad_gc_begin(toad_env_t *env) {
    if (!env) return (toad_gc_window_t){0};
    toad_env_t *root = toad_capture_root(env);
    if (!root->vars) return (toad_gc_window_t){0};
    toad_closure_chain_acquire();
    uint64_t serial = ((toad_var_table_t *)root->vars)->serial;
    toad_closure_chain_release();
    return (toad_gc_window_t){root, serial, serial, TOAD_GC_BATCH, TOAD_GC_BATCH};
}

void toad_gc_collect_batch(toad_gc_window_t *window) {
    window->remaining = TOAD_GC_BATCH;
    sweep_snapshots(window->root, window);
}

static size_t toad_add_bytes_sat(size_t total, size_t add) {
    if (total == SIZE_MAX || add > SIZE_MAX - total) return SIZE_MAX;
    return total + add;
}

static size_t toad_env_retained_bytes_inner(const toad_env_t *env, toad_measure_t *seen,
                                             size_t depth);

static size_t toad_value_retained_bytes_inner(const toad_value_t *value,
                                              toad_measure_t *seen,
                                              size_t depth) {
    size_t total = 0;
    if (!value || !seen) return 0;
    /* Defer deep subtrees instead of silently dropping them or relying on
     * an unbounded C stack. All pending views borrow from the locked walk. */
    if (depth >= TOAD_MEASURE_BATCH_DEPTH) {
        if (seen->count == SIZE_MAX ||
            !toad_grow_value_array(&seen->pending, &seen->capacity, seen->count + 1))
            return SIZE_MAX;
        seen->pending[seen->count++] = toad_value_borrow(*value);
        return 0;
    }

    switch (value->type) {
        case TOAD_VAL_COROUTINE: {
            toad_coroutine_t *g = value->data.coroutine.coro;
            if (!g || !ptr_set_mark_seen(&seen->generators, g)) return 0;
            total = toad_generator_storage_bytes(g);
            if (g->env) {
                total = toad_add_bytes_sat(total, sizeof(toad_call_frame_t));
                total = toad_add_bytes_sat(total, toad_env_retained_bytes_inner(g->env, seen, depth + 1));
            }
            for (toad_coro_frame_t *base = g->frames; base; base = base->next) {
                toad_generator_frame_t *f = (toad_generator_frame_t *)base;
                total = toad_add_bytes_sat(total, sizeof(*f));
                if (f->scope) {
                    total = toad_add_bytes_sat(total, sizeof(*f->scope));
                    total = toad_add_bytes_sat(total, toad_env_retained_bytes_inner(f->scope, seen, depth + 1));
                }
                total = toad_add_bytes_sat(total,
                    toad_value_retained_bytes_inner(&f->iterator.collection, seen, depth + 1));
                total = toad_add_bytes_sat(total,
                    toad_value_retained_bytes_inner(&f->pending, seen, depth + 1));
                const toad_pattern_cursor_t *pattern = f->pattern;
                if (pattern) {
                    total = toad_add_bytes_sat(total, sizeof(*pattern));
                    total = toad_add_bytes_sat(total, pattern->capacity * sizeof(*pattern->path));
                    for (size_t i = 0; i < pattern->capacity; ++i) {
                        const pattern_stream_t *stream = pattern->path[i].stream;
                        if (!stream) continue;
                        total = toad_add_bytes_sat(total, sizeof(*stream));
                        total = toad_add_bytes_sat(total,
                            toad_value_retained_bytes_inner(&stream->iterator.collection, seen, depth + 1));
                        total = toad_add_bytes_sat(total,
                            toad_value_retained_bytes_inner(&stream->item, seen, depth + 1));
                    }
                    total = toad_add_bytes_sat(total,
                        pattern->state.capacity * sizeof(*pattern->state.writes));
                    total = toad_add_bytes_sat(total,
                        toad_value_retained_bytes_inner(&pattern->rhs, seen, depth + 1));
                    for (size_t i = 0; i < pattern->state.count; ++i)
                        total = toad_add_bytes_sat(total,
                            toad_value_retained_bytes_inner(&pattern->state.writes[i].value, seen, depth + 1));
                }
                const toad_generator_expression_t *expr = f->expression;
                if (expr) {
                    total = toad_add_bytes_sat(total, sizeof(*expr) + expr->count * sizeof(*expr->slots));
                    total = toad_add_bytes_sat(total, expr->item_count * sizeof(*expr->items));
                    const toad_write_path_t *write = expr->write;
                    if (write) total = toad_add_bytes_sat(total, sizeof(*write));
                    if (write && write->steps) {
                        total = toad_add_bytes_sat(total, write->count * sizeof(*write->steps));
                        for (size_t i = 0; i < write->count; ++i) {
                            const toad_write_step_t *step = &write->steps[i];
                            if (step->owned_key)
                                total = toad_add_bytes_sat(total, strlen(step->owned_key) + 1);
                            total = toad_add_bytes_sat(total,
                                toad_value_retained_bytes_inner(&step->snapshot, seen, depth + 1));
                        }
                    }
                    for (size_t i = 0; i < expr->ready; ++i)
                        total = toad_add_bytes_sat(total, toad_value_retained_bytes_inner(
                            &expr->slots[i].value, seen, depth + 1));
                }
            }
            return total;
        }
        case TOAD_VAL_MAP:
        case TOAD_VAL_OBJECT: {
            if (!value->data.map.htab) return 0;
            if (!ptr_set_mark_seen(&seen->maps, value->data.map.htab)) return 0;
            total = toad_add_bytes_sat(total, toad_map_storage_bytes(value));
            if (total == SIZE_MAX) return SIZE_MAX;
            toad_map_iter_t it = toad_map_iter_begin(value);
            const char *key = NULL;
            toad_value_t child;
            while (toad_map_iter_next(&it, &key, &child)) {
                size_t child_bytes = toad_value_retained_bytes_inner(&child, seen, depth + 1u);
                total = toad_add_bytes_sat(total, child_bytes);
                if (total == SIZE_MAX) return SIZE_MAX;
            }
            return total;
        }
        case TOAD_VAL_LIST:
        case TOAD_VAL_SET: {
            if (value->data.list.items &&
                !ptr_set_mark_seen(&seen->lists, value->data.list.items))
                return 0;
            if (value->data.list.heap_owned && value->data.list.capacity > 0) {
                if ((size_t)value->data.list.capacity > SIZE_MAX / sizeof(toad_value_t))
                    return SIZE_MAX;
                total = toad_add_bytes_sat(total, value->data.list.capacity * sizeof(toad_value_t));
            }
            if (value->data.list.value_pool) {
                total = toad_add_bytes_sat(total, mem_pool_total_used(value->data.list.value_pool));
            }
            if (total == SIZE_MAX) return SIZE_MAX;
            for (size_t i = 0; i < value->data.list.count; ++i) {
                size_t child_bytes =
                    toad_value_retained_bytes_inner(&value->data.list.items[i], seen, depth + 1u);
                total = toad_add_bytes_sat(total, child_bytes);
                if (total == SIZE_MAX) return SIZE_MAX;
            }
            return total;
        }
        default:
            return 0;
    }
}

static size_t drain_measurement(toad_measure_t *seen, size_t total) {
    while (seen->count && total != SIZE_MAX) {
        /* Visiting a value may grow pending, invalidating its old slots. */
        toad_value_t value = seen->pending[--seen->count];
        total = toad_add_bytes_sat(total, toad_value_retained_bytes_inner(&value, seen, 0));
    }
    return total;
}

static size_t finish_measurement(toad_measure_t *seen, size_t total) {
    total = drain_measurement(seen, total);
    if (seen->cells.failed || seen->generators.failed || seen->lists.failed || seen->maps.failed)
        total = SIZE_MAX;
    free(seen->pending);
    ptr_set_destroy(&seen->cells);
    ptr_set_destroy(&seen->generators);
    ptr_set_destroy(&seen->lists);
    ptr_set_destroy(&seen->maps);
    return total;
}

size_t toad_value_retained_bytes(const toad_value_t *value) {
    if (!value || toad_inline_scalar(value->type)) return 0;
    toad_measure_t seen = {0};
    return finish_measurement(&seen, toad_value_retained_bytes_inner(value, &seen, 0));
}

typedef struct {
    toad_measure_t *seen;
    size_t bytes;
    size_t depth;
} field_bytes_t;

static void count_field_bytes(toad_value_t *field, void *context) {
    field_bytes_t *usage = context;
    usage->bytes = toad_add_bytes_sat(usage->bytes,
        toad_value_retained_bytes_inner(field, usage->seen, usage->depth));
}

static size_t toad_env_retained_bytes_inner(const toad_env_t *env, toad_measure_t *seen,
                                             size_t depth) {
    size_t total;
    const toad_var_table_t *vars;
    if (!env || !seen) return 0;
    total = mem_pool_total_used(&env->arena);
    vars = env->vars;
    if (!vars) return total;
    if (!vars->slots) total = toad_add_bytes_sat(total, sizeof(*vars));
    if (vars->map.initialized)
        total = toad_add_bytes_sat(total, toad_table_storage_bytes(&vars->map));
    if (vars->object) {
        field_bytes_t fields = {seen, toad_object_storage_bytes(*vars->object), depth};
        visit_object_fields(*vars->object, count_field_bytes, &fields);
        total = toad_add_bytes_sat(total, fields.bytes);
    }
    if (vars->owner_class)
        total = toad_add_bytes_sat(total,
                                   toad_value_retained_bytes_inner(vars->owner_class, seen, depth));
    for (size_t slot = 0; slot < var_capacity(vars); ++slot) {
        const toad_var_entry_t *entry =
            var_at(vars, slot);
        if (!entry) continue;
        if (slot >= vars->count && entry->name)
            total = toad_add_bytes_sat(total, strlen(entry->name) + 1);
        if (entry->cell) {
            if (!ptr_set_mark_seen(&seen->cells, entry->cell)) continue;
            total = toad_add_bytes_sat(total, sizeof(toad_cell_t));
            entry = toad_binding_slot_const(entry);
            if (entry->value.storage && mem_buffer_pool(entry->value.storage) != &env->arena &&
                mem_buffer_pool(entry->value.storage) != seen->owner_arena)
                total = toad_add_bytes_sat(total, mem_buffer_used(entry->value.storage));
        }
        if (entry->contract_pool)
            total = toad_add_bytes_sat(total, mem_pool_total_used(entry->contract_pool));
        if (entry->is_borrowed) continue;
        total = toad_add_bytes_sat(total,
                                   toad_value_retained_bytes_inner(&entry->value, seen, depth));
        if (total == SIZE_MAX) return SIZE_MAX;
    }
    return total;
}

size_t toad_env_retained_bytes(const toad_env_t *env) {
    toad_measure_t seen = {.owner_arena = env ? &env->arena : NULL};
    return finish_measurement(&seen, toad_env_retained_bytes_inner(env, &seen, 0));
}

/* Cells and suspended generators can be reached through root bindings,
 * nested objects and the snapshot chain. Use one set of identities for all
 * of them, including generators held solely by a native caller. */
static size_t measure_context(const toad_env_t *root, int include_root) {
    if (!root) return 0;
    toad_measure_t seen = {.owner_arena = &root->arena};
    size_t root_bytes = toad_env_retained_bytes_inner(root, &seen, 0);
    if (!include_root) root_bytes = drain_measurement(&seen, root_bytes);
    size_t total = root_bytes;
    toad_closure_chain_acquire();
    for (const toad_env_t *scope = root->next_closure; scope && total != SIZE_MAX;
         scope = scope->next_closure) {
        const toad_var_table_t *vars = scope->vars;
        if (vars && vars->generator) {
            toad_value_t value = {.type = TOAD_VAL_COROUTINE, .data.coroutine.coro = vars->generator};
            total = toad_add_bytes_sat(total, toad_value_retained_bytes_inner(&value, &seen, 0));
        } else {
            total = toad_add_bytes_sat(total, sizeof(*scope));
            total = toad_add_bytes_sat(total, toad_env_retained_bytes_inner(scope, &seen, 0));
        }
    }
    total = finish_measurement(&seen, total);
    toad_closure_chain_release();
    return include_root || total == SIZE_MAX ? total : total - root_bytes;
}

size_t toad_context_retained_bytes(const toad_env_t *root) {
    return measure_context(root, 1);
}

size_t toad_env_closure_chain_bytes(const toad_env_t *root) {
    return measure_context(root, 0);
}

static void toad_release_map_value(toad_value_t *map, toad_release_state_t *state) {
    if (!toad_value_is_object_like(map) || !map->data.map.htab) return;
    if (!ptr_set_mark_seen(&state->maps, map->data.map.htab)) return;

    toad_map_iter_t it = toad_map_iter_begin(map);
    const char *key;
    toad_value_t child;
    while (toad_map_iter_next(&it, &key, &child)) {
        toad_value_t *slot = toad_map_get_ptr(map, key);
        if (slot) toad_release_value(slot, state);
    }

    toad_map_free(map);
}

static void toad_release_list_value(toad_value_t *list, toad_release_state_t *state) {
    if (!list || (list->type != TOAD_VAL_LIST && list->type != TOAD_VAL_SET)) return;
    /* The first append may have created the pool before item allocation failed. */
    if (list->data.list.items && !ptr_set_mark_seen(&state->lists, list->data.list.items))
        return;

    for (size_t i = 0; i < list->data.list.count; ++i) {
        toad_release_value(&list->data.list.items[i], state);
    }

    if (list->data.list.heap_owned) {
        vec_t vec = {
            .data = list->data.list.items,
            .size = list->data.list.count,
            .capacity = list->data.list.capacity,
            .elem_size = sizeof(toad_value_t),
            .elem_stride = sizeof(toad_value_t),
            .elem_align = _Alignof(toad_value_t),
            .element_limit = SIZE_MAX / sizeof(toad_value_t),
            .initialized = true,
        };
        vec_destroy(&vec);
    }
    list->data.list.items = NULL;
    list->data.list.count = 0;
    list->data.list.capacity = 0;
    list->data.list.heap_owned = 0;
    if (list->data.list.value_pool) {
        mem_destroy(list->data.list.value_pool);
        free(list->data.list.value_pool);
        list->data.list.value_pool = NULL;
    }
}

static void toad_release_oop_field(toad_value_t *value, void *user_data) {
    toad_release_value(value, (toad_release_state_t*)user_data);
}

static void toad_release_owned_instance(toad_instance_t *instance,
                                          toad_release_state_t *state) {
    if (!instance || !state || instance->arena != state->owner_arena) return;
    if (!ptr_set_mark_seen(&state->instances, instance)) return;

    toad_instance_foreach_field(instance, toad_release_oop_field, state);
    toad_instance_destroy(instance);
}

void toad_release_value(toad_value_t *value, toad_release_state_t *state) {
    if (!value || !state) return;

    if (toad_is_oop_value(value->type) && value->storage) {
        toad_value_destroy(value);
        return;
    }
    if (value->type != TOAD_VAL_FUNCTION && value->type != TOAD_VAL_COROUTINE)
        toad_value_release_storage(value);

    switch (value->type) {
        case TOAD_VAL_LIST:
        case TOAD_VAL_SET:
            toad_release_list_value(value, state);
            break;
        case TOAD_VAL_MAP:
        case TOAD_VAL_OBJECT:
            toad_release_map_value(value, state);
            break;
        case TOAD_VAL_CLASS: {
            toad_class_t *klass = value->data.class_val.klass;
            if (klass && klass->arena == state->owner_arena &&
                ptr_set_mark_seen(&state->classes, klass)) {
                toad_class_foreach_static_field(klass, toad_release_oop_field, state);
                toad_class_destroy(klass);
            }
            break;
        }
        case TOAD_VAL_INSTANCE:
            toad_release_owned_instance(value->data.instance_val.instance, state);
            break;
        case TOAD_VAL_BOUND_METHOD:
            toad_release_owned_instance(value->data.bound_method_val.instance, state);
            break;
        case TOAD_VAL_COROUTINE:
            toad_value_destroy(value);
            break;
        case TOAD_VAL_FUNCTION:
            if (value->ownership == TOAD_VALUE_OWNED && value->data.function.closure_env) {
                toad_env_release(value->data.function.closure_env);
                value->data.function.closure_env = NULL;
            }
            break;
        case TOAD_VAL_TYPED_ARRAY:
            if (value->data.typed_array.heap_owned) free(value->data.typed_array.data);
            value->data.typed_array.data = NULL;
            value->data.typed_array.count = 0;
            value->data.typed_array.heap_owned = 0;
            break;
        default:
            break;
    }
}
