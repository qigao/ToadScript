/**
 * @file runtime.c
 * @brief runtime environment, value ownership, and symbol table support
 */

#include <toad/engine.h>
#include <toad/detail/grammar_gen.h>
#include "internal.h"
#include "var_inline.h"
#include "grammar/accessor.h"
#include <toad/class.h>
#include <cstl.h>
#include <ctype.h>
#include <math.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

#ifdef __cplusplus
#include <atomic>
#else
#include <stdatomic.h>
#endif

/* Global spin lock guarding the captured-scope closure chain shared by a
 * context root. The host may run scripts on one thread while timer/task
 * callbacks run on a coroutine event-loop thread; both mutate the chain
 * (snapshot insertion, reference counting, sweeping), so those critical
 * sections must be serialized. */
static atomic_flag toad_closure_chain_lock = ATOMIC_FLAG_INIT;

void toad_closure_chain_acquire(void) {
    while (atomic_flag_test_and_set_explicit(&toad_closure_chain_lock,
                                             memory_order_acquire)) {
    }
}

void toad_closure_chain_release(void) {
    atomic_flag_clear_explicit(&toad_closure_chain_lock, memory_order_release);
}

#ifdef _WIN32
#include <windows.h>
uintptr_t toad_current_tid(void) { return (uintptr_t)GetCurrentThreadId(); }
#else
#include <pthread.h>
uintptr_t toad_current_tid(void) { return (uintptr_t)pthread_self(); }
#endif

/* Only captured bindings need a stable address. Entries in the open-addressed
 * table may move. A cell is shared by the declaring scope and its closures,
 * and its managed payload lives in the execution root's arena. */
static void release_contract(toad_var_entry_t *entry) {
    if (entry->contract_pool) {
        mem_destroy(entry->contract_pool);
        free(entry->contract_pool);
        entry->contract_pool = NULL;
    }
    entry->contract = NULL;
}

#define binding_slot toad_binding_slot
#define binding_slot_const toad_binding_slot_const
#define inline_scalar toad_inline_scalar
#define var_name_eq toad_var_name_eq
#define scalar_matches_primitive_contract toad_scalar_matches_primitive_contract

/* Names are owned by their scope. Small call frames store short names
 * beside their values. Larger scopes use the same hash table as globals. */
static size_t toad_var_name_hash(const void *key, size_t key_size, void *context) {
    const char *const *name = (const char *const *)key;
    size_t hash = 5381u;
    (void)key_size;
    (void)context;
    if (!name || !*name) return 0u;
    for (const unsigned char *p = (const unsigned char *)*name; *p; ++p)
        hash = ((hash << 5u) + hash) ^ *p;
    return hash;
}

static bool toad_var_name_equal(const void *left, const void *right,
                                  size_t key_size, void *context) {
    const char *const *lhs = (const char *const *)left;
    const char *const *rhs = (const char *const *)right;
    (void)key_size;
    (void)context;
    return lhs && rhs && *lhs && *rhs && strcmp(*lhs, *rhs) == 0;
}

const toad_type_t *toad_env_type_arguments(const toad_env_t *env) {
    for (; env; env = env->parent) {
        const toad_var_table_t *vars = env->vars;
        if (vars && vars->type_arguments) return vars->type_arguments;
    }
    return NULL;
}

static int ensure_var_map(toad_var_table_t *vars) {
    if (!vars) return 0;
    if (vars->map.initialized) return 1;
    if (hash_map_init_bytes(&vars->map, sizeof(char *), _Alignof(char *),
                            sizeof(toad_var_entry_t), _Alignof(toad_var_entry_t),
                            SIZE_MAX, toad_var_name_hash, toad_var_name_equal, NULL) != STL_OK)
        return 0;
    vars->map_epoch = 1;
    return 1;
}

static int init_var_table(toad_var_table_t *vars, toad_frame_slot_t *slots) {
    if (slots) {
        vars->map.initialized = false;
        vars->map.size = 0;
        vars->block_scope = 0;
        vars->module_scope = 0;
        vars->marked = 0;
        vars->sweeping = 0;
        vars->captured = 0;
        atomic_init(&vars->has_writes, 0);
        vars->serial = 0;
        vars->map_epoch = 0;
        vars->trial_refs = 0;
        vars->pending = NULL;
        vars->object = NULL;
        vars->owner_class = NULL;
        vars->generator = NULL;
        vars->writes = NULL;
        vars->type_arguments = NULL;
        vars->promise_site = NULL;
        vars->slots = slots;
        vars->count = 0;
        vars->free_frames = NULL;
        vars->free_frame_count = 0;
        vars->map_cache = NULL;
        vars->call_cache = NULL;
        vars->vm_scratch = NULL;
        return 1;
    }
    memset(vars, 0, sizeof(*vars));
    atomic_init(&vars->has_writes, 0);
    return 1;
}

static toad_var_table_t *toad_var_table_new(void) {
    toad_var_table_t *vars = calloc(1, sizeof(*vars));
    if (!vars) return NULL;
    atomic_init(&vars->has_writes, 0);
    return vars;
}

static inline toad_var_entry_t *var_local(toad_var_table_t *vars, const char *name) {
    for (size_t i = 0; i < vars->count; ++i)
        if (var_name_eq(vars->slots[i].name, name))
            return &vars->slots[i].entry;
    if (!vars->map.size) return NULL;
    if (vars->map_cache) {
        size_t idx = (((uintptr_t)name >> 3) ^ ((uintptr_t)name >> 11)) & (TOAD_MAP_CACHE_SIZE - 1);
        toad_var_cache_slot_t *c = &vars->map_cache[idx];
        if (c->key == name && c->epoch == vars->map_epoch &&
            var_name_eq(c->entry->name, name))
            return c->entry;
        toad_var_entry_t *found = hash_map_get(&vars->map, &name);
        if (found) {
            c->key = name;
            c->entry = found;
            c->epoch = vars->map_epoch;
        }
        return found;
    }
    toad_var_entry_t *found = hash_map_get(&vars->map, &name);
    if (found && !vars->slots) {
        vars->map_cache = calloc(TOAD_MAP_CACHE_SIZE, sizeof(*vars->map_cache));
        if (vars->map_cache) {
            size_t idx = (((uintptr_t)name >> 3) ^ ((uintptr_t)name >> 11)) & (TOAD_MAP_CACHE_SIZE - 1);
            vars->map_cache[idx] = (toad_var_cache_slot_t){name, found, vars->map_epoch};
        }
    }
    return found;
}


typedef struct {
    toad_instance_t *instance;
    toad_env_t *env;
} toad_instance_clone_ctx_t;

typedef struct {
    toad_class_t *source;
    toad_class_t *klass;
    toad_env_t *env;
} toad_class_clone_ctx_t;

static void toad_clone_instance_field(const char *name, toad_value_t *value,
                                        void *user_data) {
    toad_instance_clone_ctx_t *ctx = (toad_instance_clone_ctx_t*)user_data;
    if (!ctx || !ctx->instance || !ctx->env || !name || !value) return;

    toad_value_t cloned = toad_value_clone_to_env(*value, ctx->env);
    toad_instance_set_field(ctx->instance, name, cloned);
    toad_value_destroy(&cloned);
}

static void toad_clone_class_static_field(const char *name, toad_value_t *value,
                                            void *user_data) {
    toad_class_clone_ctx_t *ctx = (toad_class_clone_ctx_t*)user_data;
    if (!ctx || !ctx->source || !ctx->klass || !ctx->env || !name || !value) return;

    toad_value_t cloned;
    if (value->type == TOAD_VAL_CLASS &&
        value->data.class_val.klass == ctx->source) {
        cloned = toad_val_class(ctx->klass);
    } else {
        cloned = toad_value_clone_to_env(*value, ctx->env);
    }

    {
        int access = toad_class_get_static_field_access(
            ctx->source, name, NULL);
        const char *declared_type = toad_class_get_static_field_type(
            ctx->source, name);
        toad_class_declare_static_field_typed(
            ctx->klass, name, declared_type, cloned, access);
    }
    toad_value_destroy(&cloned);
}

static void toad_clone_class_static_fields(toad_class_t *source,
                                             toad_class_t *klass,
                                             toad_env_t *env) {
    if (!source || !klass || !env) return;

    if (source->prototype && klass->prototype) {
        toad_clone_class_static_fields(source->prototype, klass->prototype, env);
    }

    toad_class_clone_ctx_t ctx = {
        .source = source,
        .klass = klass,
        .env = env
    };
    toad_class_foreach_named_static_field(source, toad_clone_class_static_field, &ctx);
}

toad_value_t toad_value_clone_to_env(toad_value_t value, toad_env_t *dst_env) {
    if (!dst_env) return value;
    if (toad_is_oop_value(value.type) && (value.storage || toad_object_storage(value)))
        return toad_value_retain(value);

    switch (value.type) {
        case TOAD_VAL_STRING:
        case TOAD_VAL_BYTES:
        case TOAD_VAL_BIGINT:
        case TOAD_VAL_ENUM:
        case TOAD_VAL_FLAGS:
        case TOAD_VAL_VECTOR:
        case TOAD_VAL_TYPED_ARRAY: {
            toad_value_t copied = {0};
            if (toad_value_copy_to_env(value, dst_env, &copied) == 0) return copied;
            copied.type = TOAD_VAL_NULL;
            return copied;
        }
        case TOAD_VAL_LIST:
        case TOAD_VAL_SET: {
            toad_value_t cloned = value.type == TOAD_VAL_SET ? toad_val_set_empty()
                                                                 : toad_val_list_empty();
            if (!value.data.list.items || value.data.list.count == 0) return cloned;
            for (size_t i = 0; i < value.data.list.count; ++i) {
                toad_value_t child = toad_value_clone_to_env(
                    toad_value_borrow(value.data.list.items[i]), dst_env);
                if (dst_env->aborted || toad_list_push(&cloned, child) != 0) {
                    toad_value_destroy(&child);
                    toad_value_destroy(&cloned);
                    dst_env->aborted = 1;
                    snprintf(dst_env->error_msg, sizeof(dst_env->error_msg),
                             "failed to clone list value");
                    return (toad_value_t){ .type = TOAD_VAL_NULL };
                }
                toad_value_destroy(&child);
            }
            return cloned;
        }
        case TOAD_VAL_MAP:
        case TOAD_VAL_OBJECT: {
            toad_value_t cloned = value.type == TOAD_VAL_OBJECT
                ? toad_val_object()
                : toad_val_map();
            toad_map_iter_t it = toad_map_iter_begin(&value);
            const char *key;
            toad_value_t child;
            while (toad_map_iter_next(&it, &key, &child)) {
                toad_value_t cloned_child = toad_value_clone_to_env(child, dst_env);
                if (dst_env->aborted ||
                    toad_map_set(&cloned, key, cloned_child) != 0) {
                    toad_value_destroy(&cloned_child);
                    toad_value_destroy(&cloned);
                    dst_env->aborted = 1;
                    snprintf(dst_env->error_msg, sizeof(dst_env->error_msg),
                             "failed to clone map value");
                    return (toad_value_t){ .type = TOAD_VAL_NULL };
                }
                toad_value_destroy(&cloned_child);
            }
            if (toad_map_is_enum(&value)) toad_map_freeze_enum(&cloned);
            return cloned;
        }
        case TOAD_VAL_CLASS: {
            toad_class_t *src = value.data.class_val.klass;
            if (!src || src->arena == &dst_env->arena) return value;

            toad_class_t *copy = toad_class_clone_to_arena(src, &dst_env->arena);
            if (!copy) {
                toad_value_t null_value;
                memset(&null_value, 0, sizeof(null_value));
                null_value.type = TOAD_VAL_NULL;
                return null_value;
            }

            toad_clone_class_static_fields(src, copy, dst_env);
            return toad_val_class(copy);
        }
        case TOAD_VAL_INSTANCE: {
            toad_instance_t *src = value.data.instance_val.instance;
            if (!src || src->arena == &dst_env->arena) return value;

            toad_class_t *klass = toad_class_clone_to_arena(src->klass, &dst_env->arena);
            if (!klass) {
                toad_value_t null_value;
                memset(&null_value, 0, sizeof(null_value));
                null_value.type = TOAD_VAL_NULL;
                return null_value;
            }
            toad_clone_class_static_fields(src->klass, klass, dst_env);

            toad_instance_t *copy = toad_instance_create(klass, &dst_env->arena);
            if (!copy) {
                toad_value_t null_value;
                memset(&null_value, 0, sizeof(null_value));
                null_value.type = TOAD_VAL_NULL;
                return null_value;
            }

            const toad_type_t *arguments = toad_instance_type_arguments(src);
            if (!toad_bind_instance_types(copy, arguments, dst_env)) {
                toad_instance_destroy(copy);
                return (toad_value_t){ .type = TOAD_VAL_NULL };
            }
            toad_instance_clone_ctx_t ctx = { .instance = copy, .env = dst_env };
            toad_instance_foreach_named_field(src, toad_clone_instance_field, &ctx);
            return toad_val_instance(copy);
        }
        case TOAD_VAL_BOUND_METHOD: {
            toad_value_t instance_value =
                toad_val_instance(value.data.bound_method_val.instance);
            toad_value_t cloned_instance =
                toad_value_clone_to_env(instance_value, dst_env);
            if (cloned_instance.type != TOAD_VAL_INSTANCE) return cloned_instance;

            toad_func_t *method = value.data.bound_method_val.method;
            if (method && method->owner_class &&
                method->owner_class != cloned_instance.data.instance_val.instance->klass) {
                toad_func_t *cloned_method =
                    toad_class_lookup_method_arity(
                        cloned_instance.data.instance_val.instance->klass,
                        method->name, 0, method->data.script.arg_count);
                if (cloned_method) method = cloned_method;
            }

            return toad_val_bound_method(cloned_instance.data.instance_val.instance,
                                           method);
        }
        case TOAD_VAL_COROUTINE:
        case TOAD_VAL_FUNCTION:
            /* A cloned function value independently owns the captured-scope
             * reference; every release path drops one reference per clone.
             * With capture-by-need snapshots this no longer chain-captures the
             * previous closure value, and it keeps captured variables alive. */
            return toad_value_retain(value);
        default:
            return value;
    }
}

static int toad_value_is_reference_type(toad_value_t value) {
    switch (value.type) {
        case TOAD_VAL_CLASS:
        case TOAD_VAL_INSTANCE:
        case TOAD_VAL_BOUND_METHOD:
        case TOAD_VAL_FUNCTION:
        case TOAD_VAL_COROUTINE:
            return 1;
        default:
            return 0;
    }
}

static toad_value_t toad_value_store_to_env(toad_value_t value, toad_env_t *dst_env) {
    if (toad_value_is_reference_type(value)) {
        /* The environment entry becomes a reference holder: function values
         * take one reference on the captured scope so replacing or freeing the
         * entry can drop it symmetrically in toad_env_release_stored_value. */
        return toad_value_retain(value);
    }

    if (value.ownership == TOAD_VALUE_OWNED && value.storage &&
        mem_buffer_pool(value.storage) == &dst_env->arena)
        return value;

    /* Containers own their storage but retain object identity for nested reference
     * values. This is required for collections of observers, callbacks, and class
     * instances; deep-cloning those elements would change identity and can bind
     * them to the lifetime of a temporary method environment. */
    if (value.type == TOAD_VAL_LIST || value.type == TOAD_VAL_SET ||
        toad_value_is_object_like(&value)) {
        toad_value_t stored;
        if (toad_value_copy_to_env(value, dst_env, &stored) != 0)
            return (toad_value_t){.type = TOAD_VAL_NULL};
        return stored;
    }
    return toad_value_clone_to_env(value, dst_env);
}

static void toad_env_release_stored_value(toad_env_t *env, toad_value_t *value) {
    toad_release_state_t state;

    if (!env || !value) return;
    if (inline_scalar(value->type)) return;
    if (toad_value_is_reference_type(*value)) {
        if (value->type == TOAD_VAL_COROUTINE || toad_is_oop_value(value->type))
            toad_value_destroy(value);
        if (value->type == TOAD_VAL_FUNCTION && value->ownership == TOAD_VALUE_OWNED &&
            value->data.function.closure_env) {
            toad_release_function_binding(value->data.function.closure_env);
            value->data.function.closure_env = NULL;
        }
        return;
    }

    memset(&state, 0, sizeof(state));
    state.owner_arena = &env->arena;
    toad_release_value(value, &state);
    toad_release_state_destroy(&state);
}

static int bind_entry(toad_env_t *env, const char *name, toad_value_t value, int is_constant,
                      toad_binding_mode_t mode, toad_var_entry_t *entry) {
    if (!env || !name || env->aborted) return 0;
    toad_var_table_t *vars = env->vars;
    if (!vars) goto allocation_failed;
    if (entry && binding_slot(entry)->is_constant) return 0;

    /* Reserve a new name before accepting ownership of a same-arena payload.
     * No callback or further table mutation runs while preparing the value. */
    int inserting = !entry;
    int inline_slot = 0;
    if (inserting && vars->slots && vars->count < TOAD_FRAME_SLOTS &&
        strlen(name) < TOAD_FRAME_NAME_BYTES) {
        toad_frame_slot_t *slot = &vars->slots[vars->count++];
        memcpy(slot->name, name, strlen(name) + 1);
        slot->entry = (toad_var_entry_t){.name = slot->name, .value.type = TOAD_VAL_NULL};
        entry = &slot->entry;
        inline_slot = 1;
    } else if (inserting) {
        if (!ensure_var_map(vars)) goto allocation_failed;
        toad_var_entry_t added = { .name = strdup(name), .value.type = TOAD_VAL_NULL };
        if (!added.name || hash_map_put(&vars->map, &added.name, &added) != STL_OK) {
            free(added.name);
            goto allocation_failed;
        }
        ++vars->map_epoch;
        entry = hash_map_get(&vars->map, &name);
    }

    toad_env_t *owner = entry->cell ? entry->cell->owner : env;
    entry = binding_slot(entry);
    if (entry->revision == UINT64_MAX) {
        env->aborted = 1;
        snprintf(env->error_msg, sizeof(env->error_msg), "Binding revision overflow");
        return 0;
    }
    toad_value_t stored = value;
    if (!inline_scalar(value.type)) {
        if (mode == TOAD_BIND_STORE) stored = toad_value_store_to_env(value, owner);
        else if (mode == TOAD_BIND_CLONE) stored = toad_value_clone_to_env(value, owner);
        else if (mode == TOAD_BIND_MOVE) stored.ownership = TOAD_VALUE_OWNED;
        if (!owner->aborted && entry->contract &&
            (mode == TOAD_BIND_STORE || mode == TOAD_BIND_MOVE) &&
            !toad_materialize_elements(entry->contract, &stored, owner)) {
            if (mode == TOAD_BIND_STORE &&
                (!value.storage || value.ownership != TOAD_VALUE_OWNED || value.storage != stored.storage))
                toad_value_destroy(&stored);
        }
    }
    if (owner->aborted) {
        if (owner != env) {
            env->aborted = 1;
            snprintf(env->error_msg, sizeof(env->error_msg), "%s", owner->error_msg);
        }
        if (inline_slot) --vars->count;
        else if (inserting) {
            toad_var_entry_t removed;
            if (hash_map_remove(&vars->map, &name, &removed) == STL_OK) {
                ++vars->map_epoch;
                free(removed.name);
            }
        }
        return 0;
    }
    if (!inserting && !entry->is_borrowed && !inline_scalar(entry->value.type))
        toad_env_release_stored_value(owner, &entry->value);
    entry->value = stored;
    ++entry->revision;
    entry->uninitialized = 0;
    entry->is_constant = is_constant;
    entry->is_borrowed = mode == TOAD_BIND_BORROW;
    return 1;

allocation_failed:
    env->aborted = 1;
    snprintf(env->error_msg, sizeof(env->error_msg), "failed to allocate variable binding");
    return 0;
}

int toad_env_bind_local(toad_env_t *env, const char *name, toad_value_t value,
                               int is_constant, toad_binding_mode_t mode) {
    toad_var_entry_t *entry = env && env->vars && name ? var_local(env->vars, name) : NULL;
    return bind_entry(env, name, value, is_constant, mode, entry);
}

int toad_env_bind_local_move(toad_env_t *env, const char *name, toad_value_t *value,
                             int is_constant) {
    if (!value || !toad_value_is_movable_container(value))
        return value ? toad_env_bind_local(env, name, *value, is_constant, TOAD_BIND_STORE) : 0;
    toad_var_entry_t *entry = env && env->vars && name ? var_local(env->vars, name) : NULL;
    if (!bind_entry(env, name, *value, is_constant, TOAD_BIND_MOVE, entry)) return 0;
    *value = (toad_value_t){.type = TOAD_VAL_NULL};
    return 1;
}

void toad_env_set_local(toad_env_t *env, const char *name, toad_value_t value) {
    (void)toad_env_bind_local(env, name, value, 0, TOAD_BIND_STORE);
}

int toad_env_bind_constant(toad_env_t *env, const char *name, toad_value_t value) {
    return toad_env_bind_local(env, name, value, 1, TOAD_BIND_STORE);
}

int toad_env_bind_constant_borrowed_if_absent(toad_env_t *env, const char *name,
                                              toad_value_t value) {
    if (!env || !env->vars || !name) return 0;
    if (var_local(env->vars, name)) return 1;
    return toad_env_bind_local(env, name, value, 1, TOAD_BIND_BORROW);
}

void toad_env_set_local_borrowed(toad_env_t *env, const char *name, toad_value_t value) {
    (void)toad_env_bind_local(env, name, value, 0, TOAD_BIND_BORROW);
}

/* The returned slot is borrowed only until the next table mutation. */
toad_var_entry_t *toad_env_find_binding(toad_env_t *env, const char *name,
                                               toad_env_t **owner) {
    if (!name) return NULL;
    for (toad_env_t *scope = env; scope; scope = scope->parent) {
        if (!scope->vars) continue;
        toad_var_entry_t *entry = var_local(scope->vars, name);
        if (entry) {
            if (owner) *owner = scope;
            return entry;
        }
    }
    return NULL;
}

int toad_env_has_local(toad_env_t *env, const char *name) {
    return env && env->vars && name && var_local(env->vars, name) != NULL;
}

/* Selection precedes evaluation of index and rhs. A script can grow the
 * table or rebind the variable in either expression. Never hold a slot
 * pointer across evaluation. A replaced receiver is no longer writable. */
static inline int select_collection(toad_env_t *env, const char *name, uint64_t *revision,
                                    toad_value_t *borrowed) {
    toad_var_entry_t *slot = binding_slot(toad_env_find_binding(env, name, NULL));
    if (!slot || slot->uninitialized) return 0;
    *revision = slot->revision;
    if (borrowed) *borrowed = toad_value_borrow(slot->value);
    return slot->is_constant ? -1 : 1;
}

int toad_env_select_collection(toad_env_t *env, const char *name, uint64_t *revision) {
    return select_collection(env, name, revision, NULL);
}

int toad_env_select_index(toad_env_t *env, const char *name, uint64_t *revision,
                          toad_value_t *borrowed) {
    return select_collection(env, name, revision, borrowed);
}

toad_value_t *toad_env_edit_collection(toad_env_t *env, const char *name, uint64_t revision) {
    toad_env_t *owner = NULL;
    toad_var_entry_t *entry = toad_env_find_binding(env, name, &owner);
    if (entry && entry->cell) owner = entry->cell->owner;
    toad_var_entry_t *slot = binding_slot(entry);
    if (!slot || slot->uninitialized || slot->is_constant || slot->revision != revision)
        return NULL;
    toad_value_t input = slot->value;
    /* A bound vector can share its buffer with another variable or a host
     * view. Detach before editing so assignment retains DSL value semantics. */
    int detach = input.type == TOAD_VAL_VECTOR && input.data.vector.size &&
                 (slot->is_borrowed || !input.storage || mem_buffer_ref_count(input.storage) > 1);
    if (slot->is_borrowed || detach) {
        if (detach) input = toad_val_vec(input.data.vector.data, input.data.vector.size);
        toad_value_t owned;
        if (toad_value_copy_to_env(input, owner, &owned) != 0) {
            env->aborted = 1;
            return NULL;
        }
        if (!slot->is_borrowed) toad_env_release_stored_value(owner, &slot->value);
        slot->value = owned;
        slot->is_borrowed = 0;
    }
    return &slot->value;
}

const toad_type_t *toad_env_annotation(toad_env_t *env, const char *name) {
    toad_var_entry_t *entry = binding_slot(toad_env_find_binding(env, name, NULL));
    return entry ? entry->contract : NULL;
}

/* A call retains its definition through the last use of all parameters.
 * A shared cell or a global can outlive that definition and takes a private
 * copy. Copy a single projected field, without its source's siblings. */
static int store_contract(toad_env_t *env, toad_var_entry_t *entry, const char *name,
                          const toad_type_t *type, int borrow) {
    mem_pool_t *pool = NULL;
    if (type && !borrow) {
        pool = malloc(sizeof(*pool));
        if (!pool || mem_init(pool, 0) != 0) {
            free(pool);
            goto failed;
        }
        toad_type_t single = *type;
        single.next = NULL;
        type = toad_bind_contract(&single, env, pool, NULL);
        if (type == &single) type = toad_type_copy(&single, pool);
        if (!type) {
            mem_destroy(pool);
            free(pool);
            goto failed;
        }
    }
    release_contract(entry);
    entry->contract = type;
    entry->contract_pool = pool;
    return 1;
failed:
    env->aborted = 1;
    snprintf(env->error_msg, sizeof(env->error_msg), "Failed to store type of '%s'", name);
    return 0;
}

static int annotate_binding(toad_env_t *env, const char *name, const toad_type_t *type,
                            int parameter) {
    toad_var_entry_t *local = toad_env_find_binding(env, name, NULL);
    toad_var_entry_t *entry = binding_slot(local);
    if (!entry) {
        env->aborted = 1;
        snprintf(env->error_msg, sizeof(env->error_msg), "Cannot annotate missing binding '%s'", name);
        return 0;
    }
    if (type && !entry->is_borrowed && !toad_materialize_elements(type, &entry->value, env))
        return 0;
    return store_contract(env, entry, name, type, parameter && !local->cell);
}

int toad_env_annotate(toad_env_t *env, const char *name, const toad_type_t *type) {
    return annotate_binding(env, name, type, 0);
}

int toad_env_binding_is_constant(toad_env_t *env, const char *name, int local_only) {
    toad_env_t *scope;
    toad_var_entry_t *entry = toad_env_find_binding(env, name, &scope);
    return entry && (!local_only || scope == env) && binding_slot(entry)->is_constant;
}

toad_env_t *toad_env_function_scope(toad_env_t *env) {
    while (env && env->parent && env->vars && ((toad_var_table_t *)env->vars)->block_scope)
        env = env->parent;
    return env;
}

int toad_env_reserve_var(toad_env_t *env, const char *name) {
    if (!env || !env->vars || !name) return 0;
    if (var_local(env->vars, name)) return 1;
    return toad_env_bind_local(env, name, (toad_value_t){.type = TOAD_VAL_NULL},
                               0, TOAD_BIND_STORE);
}

/* Reserve before the first statement so reads (including from a closure)
 * cannot silently fall through to a shadowed outer variable. A new run of
 * the same top-level program can initialize its previous bindings again. */
int toad_env_reserve_lexical(toad_env_t *env, const char *name) {
    if (!env || !env->vars || !name) return 0;
    toad_var_entry_t *local = var_local(env->vars, name);
    toad_var_entry_t *slot = binding_slot(local);
    if (local && local->cell && slot->lexical) {
        /* A previous execution may have published this binding. Redeclaring
         * it starts a fresh lexical lifetime, even on a reused AST. */
        if (!toad_env_next_iteration(env, name, 0)) return 0;
        slot = local;
    }
    if (!slot) {
        if (!toad_env_bind_local(env, name, (toad_value_t){.type = TOAD_VAL_NULL},
                                  0, TOAD_BIND_STORE)) return 0;
        slot = var_local(env->vars, name);
    } else if (!slot->lexical && slot->is_constant) {
        throw_error(env, NULL, "Cannot redeclare constant '%s'", name);
        return 0;
    }
    release_contract(slot);
    slot->uninitialized = 1;
    slot->lexical = 1;
    slot->is_constant = 0;
    return 1;
}

int toad_env_has_captured_locals(const toad_env_t *env) {
    const toad_var_table_t *vars = env->vars;
    return vars && vars->captured;
}

/* The next iteration reuses an unobserved slot. Only an escaped binding
 * needs a fresh copy. The previous cell remains owned by its closures. */
int toad_env_next_iteration(toad_env_t *env, const char *name, int copy) {
    if (!env || !env->vars || !name) return 0;
    toad_var_entry_t *entry = var_local(env->vars, name);
    if (!entry) return !copy;
    if (entry->cell) {
        toad_cell_t *cell = entry->cell;
        toad_value_t value = copy ? toad_value_clone_to_env(cell->binding.value, env)
                                  : (toad_value_t){.type = TOAD_VAL_NULL};
        if (env->aborted) return 0;
        /* Finish all allocations while the previous cell is still linked.
         * A failed contract copy must leave it owned by the current scope. */
        if (copy && cell->binding.contract &&
            !store_contract(env, entry, name, cell->binding.contract, 0)) {
            toad_env_release_stored_value(env, &value);
            return 0;
        }
        if (!entry->is_borrowed) toad_env_release_stored_value(env, &entry->value);
        entry->cell = NULL;
        entry->value = value;
        entry->revision = cell->binding.revision;
        entry->is_borrowed = 0;
        if (--cell->refs == 0) {
            release_contract(&cell->binding);
            toad_env_release_stored_value(cell->owner, &cell->binding.value);
            free(cell);
        }
    }
    if (!copy) entry->is_constant = 0;
    return 1;
}

int toad_env_assign(toad_env_t *env, const char *name, toad_value_t value) {
    toad_env_t *scope = env;
    toad_var_entry_t *entry = toad_env_find_binding(env, name, &scope);
    if (!entry) scope = toad_env_function_scope(env);
    else if (binding_slot(entry)->uninitialized) {
        throw_error(env, NULL, "Cannot assign '%s' before initialization", name);
        return 0;
    }
    if (entry && binding_slot(entry)->contract &&
        !toad_check_value(binding_slot(entry)->contract,value,env,NULL,name)) return 0;
    int assigned = bind_entry(scope, name, value, 0, TOAD_BIND_STORE, entry);
    if (!assigned && scope != env && scope->aborted) {
        env->aborted = 1;
        snprintf(env->error_msg, sizeof(env->error_msg), "%s", scope->error_msg);
    }
    return assigned;
}

int toad_env_assign_scalar(toad_env_t *env, const char *name, toad_value_t value) {
    if (!env || !name || env->aborted) return 0;
    toad_var_entry_t *entry = toad_env_find_binding(env, name, NULL);
    if (entry) {
        toad_var_entry_t *slot = binding_slot(entry);
        if (!slot->uninitialized && !slot->is_constant &&
            scalar_matches_primitive_contract(slot->contract, value) &&
            !slot->is_borrowed && inline_scalar(slot->value.type) &&
            slot->revision != UINT64_MAX) {
            slot->value = value;
            ++slot->revision;
            return 1;
        }
    }
    return toad_env_assign(env, name, value);
}

int toad_env_move_object(toad_env_t *env, const char *name, toad_value_t *value, toad_value_t *out) {
    if (!env || !name || !value || !out || env->aborted ||
        !toad_value_is_movable_container(value))
        return 0;
    toad_env_t *scope = env;
    toad_var_entry_t *entry = toad_env_find_binding(env, name, &scope);
    if (!entry) return 0;
    toad_var_entry_t *slot = binding_slot(entry);
    if (slot->uninitialized || slot->is_constant || slot->contract ||
        slot->revision == UINT64_MAX)
        return 0;
    toad_env_t *owner = entry->cell ? entry->cell->owner : scope;
    if (!slot->is_borrowed && !inline_scalar(slot->value.type))
        toad_env_release_stored_value(owner, &slot->value);
    slot->value = *value;
    slot->value.ownership = TOAD_VALUE_OWNED;
    slot->is_borrowed = 0;
    ++slot->revision;
    *value = (toad_value_t){.type = TOAD_VAL_NULL};
    *out = toad_value_borrow(slot->value);
    return 1;
}

int toad_env_update_scalar(toad_env_t *env, const char *name, int op, toad_value_t rhs,
                           int postfix, toad_value_t *out) {
    if (!env || !name || !out || env->aborted) return 0;
    toad_var_entry_t *entry = toad_env_find_binding(env, name, NULL);
    if (!entry) return 0;
    return toad_fast_update_scalar_entry(binding_slot(entry), op, rhs, postfix, out);
}

void toad_env_set(toad_env_t *env, const char *name, toad_value_t value) {
    (void)toad_env_assign(env, name, value);
}

// Symbol Table Implementation
static void toad_env_init_storage(toad_env_t *env, toad_call_frame_t *frame) {
    if (env) {
        memset(env, 0, offsetof(toad_env_t, error_msg));
        env->error_msg[0] = '\0';
        env->error_line = 0;
        env->error_column = 0;
        env->safe_point = NULL;
        env->safe_point_user_data = NULL;
        env->structure_epoch = 0;

        if (frame) {
            if (init_var_table(&frame->vars, frame->slots)) env->vars = &frame->vars;
        } else {
            env->vars = toad_var_table_new();
        }
        env->funcs = NULL;

        env->modules = NULL;
        env->module_count = 0;
        env->flow = toad_FLOW_NORMAL;
        env->return_value.type = TOAD_VAL_NUMBER;
        env->return_value.data.number = 0.0;
        env->parent = NULL;
        if (mem_init(&env->arena, 0) != 0) {
            env->aborted = 1;
            snprintf(env->error_msg, sizeof(env->error_msg), "failed to allocate scope arena");
        }

        // Safety Limits Defaults
        env->max_recursion = 100;
        env->curr_recursion = 0;
        env->max_loop_iterations = 10000;
        env->curr_loop_iterations = 0;
        env->max_nodes = 100000;
        env->curr_nodes = 0;
        env->max_external_value_bytes = 4U * 1024U * 1024U;

        if (!env->vars && !env->aborted) {
            env->aborted = 1;
            snprintf(env->error_msg, sizeof(env->error_msg), "failed to allocate variable table");
        }
    }
}

static void init_child(toad_env_t *env, toad_env_t *parent, toad_call_frame_t *frame) {
    if (!env || !parent) return;
    toad_env_init_storage(env, frame);
    env->parent = parent;
    env->eval_node = parent->eval_node;
    env->exec_script_body = parent->exec_script_body;
    env->try_fast_expr = parent->try_fast_expr;
    env->try_fast_expr_user_data = parent->try_fast_expr_user_data;
    env->safe_point = parent->safe_point;
    env->safe_point_user_data = parent->safe_point_user_data;
    env->max_recursion = parent->max_recursion;
    env->max_loop_iterations = parent->max_loop_iterations;
    env->max_nodes = parent->max_nodes;
    env->max_external_value_bytes = parent->max_external_value_bytes;
}

static void check_return_contract(const toad_type_t *type, toad_value_t result,
                                  toad_env_t *env, const toad_node_t *body,
                                  const char *where, int predicate_matches) {
    if (toad_check_value(type, result, env, body, where) && predicate_matches >= 0 &&
        predicate_matches != !!result.data.boolean)
        throw_error(env, body, "Type predicate disagrees with parameter '%s'", type->result->key);
}

/* Pure numeric callbacks use the usual AST evaluator. The plan is immutable
 * and may be copied, so keep all mutable locals in this invocation. A kernel
 * has its own node budget and still inherits its parent's safe points. */
int toad_eval_scalar_lambda(toad_env_t *parent, const toad_node_t *lambda, const double *args,
                            size_t count, double *out) {
    if (!parent || !lambda || lambda->type != TOAD_NODE_FUNCTION_EXPRESSION ||
        !args || !out || count != lambda->data.func_def.arg_count || parent->aborted ||
        parent->flow == toad_FLOW_THROW) return 0;
    toad_call_frame_t frame;
    toad_env_t *local = &frame.env;
    const toad_node_t *body = lambda->data.func_def.body;
    init_child(local, parent, &frame);
    local->max_nodes = UINT32_MAX;
    local->max_loop_iterations = UINT32_MAX;
    for (size_t i = 0; i < count && !local->aborted; ++i) {
        const toad_node_t *param = lambda->data.func_def.arg_params[i];
        toad_env_set_local(local, param->data.variable.name, toad_val_num(args[i]));
    }
    toad_value_t result = local->aborted ? toad_val_num(0) : toad_eval(body, local);
    if (local->flow == toad_FLOW_RETURN) {
        result = local->return_value;
        local->flow = toad_FLOW_NORMAL;
    }
    if (!local->aborted && local->flow == toad_FLOW_NORMAL && body->annotation) {
        const toad_type_t *type = body->annotation;
        int matches = -1;
        if (toad_is_predicate(type) && (size_t)type->result->literal.integer < count)
            matches = toad_type_accepts(type->children, toad_val_num(args[type->result->literal.integer]), local);
        check_return_contract(type, result, local, body, "Scalar callback return", matches);
    }

    int ok = 0;
    if (local->aborted || local->flow == toad_FLOW_THROW) {
        parent->aborted |= local->aborted;
        if (local->flow == toad_FLOW_THROW) {
            /* A thrown string can borrow the child error buffer. */
            parent->flow = toad_FLOW_THROW;
            parent->error_value = toad_value_clone_to_env(local->error_value, parent);
            toad_value_destroy(&local->error_value);
        }
        if (local->error_msg[0])
            snprintf(parent->error_msg, sizeof(parent->error_msg), "%s", local->error_msg);
        if (local->error_line) {
            parent->error_line = local->error_line;
            parent->error_column = local->error_column;
        }
    } else if (local->flow == toad_FLOW_NORMAL) {
        switch (result.type) {
            case TOAD_VAL_NUMBER: *out = result.data.number; ok = 1; break;
            case TOAD_VAL_INTEGER: *out = (double)result.data.integer; ok = 1; break;
            case TOAD_VAL_BOOL: *out = result.data.boolean ? 1.0 : 0.0; ok = 1; break;
            case TOAD_VAL_NULL: *out = 0.0; ok = 1; break;
            default: break;
        }
    }
    toad_value_destroy(&result);
    toad_env_free(local);
    return ok;
}

static void seq_fast_init_frame(toad_seq_fast_frame_t *sf) {
    toad_env_t *local = &sf->frame.env;
    toad_env_t *caller = sf->caller;
    init_child(local, sf->parent_scope, &sf->frame);
    local->eval_node = caller->eval_node ? caller->eval_node : sf->parent_scope->eval_node;
    local->exec_script_body =
        caller->exec_script_body ? caller->exec_script_body : sf->parent_scope->exec_script_body;
    local->try_fast_expr =
        caller->try_fast_expr ? caller->try_fast_expr : sf->parent_scope->try_fast_expr;
    local->try_fast_expr_user_data =
        caller->try_fast_expr ? caller->try_fast_expr_user_data : sf->parent_scope->try_fast_expr_user_data;
    local->current_class = sf->parent_scope->current_class;
    local->current_method_is_static = sf->parent_scope->current_method_is_static;
    local->current_method_is_constructor = 0;
    local->max_recursion = caller->max_recursion;
    local->max_loop_iterations = caller->max_loop_iterations;
    local->max_nodes = caller->max_nodes;
    for (size_t i = 0; i < sf->param_count; ++i) {
        toad_frame_slot_t *slot = &sf->frame.slots[sf->frame.vars.count++];
        memcpy(slot->name, sf->param_names[i], sf->param_lens[i] + 1);
        slot->entry = (toad_var_entry_t){
            .name = slot->name,
            .value = toad_val_num(0),
            .contract = sf->param_types[i],
            .revision = 1
        };
    }
}

int toad_seq_fast_begin(toad_seq_fast_frame_t *sf, toad_value_t callback, size_t arity,
                        toad_env_t *caller, const toad_node_t *site) {
    (void)site;
    memset(sf, 0, sizeof(*sf));
    if (!caller || caller->safe_point || caller->exec_script_body ||
        callback.type != TOAD_VAL_FUNCTION ||
        (callback.flags & TOAD_FUNC_FLAG_PROMISE_SETTLER) ||
        callback.data.function.owner_class != NULL)
        return 0;
    const toad_node_t *body = callback.data.function.body;
    if (!body || body->type_args) return 0;
    if (body->type == TOAD_NODE_BLOCK &&
        (body->data.block.is_generator || body->data.block.bind_receiver ||
         body->data.block.has_var || body->data.block.is_async_body))
        return 0;
    if (body->annotation) {
        const toad_type_t *rt = body->annotation;
        if (rt->kind != TOAD_TYPE_NAME || rt->children || rt->result || !rt->name ||
            (strcmp(rt->name, "number") != 0 && strcmp(rt->name, "boolean") != 0 &&
             strcmp(rt->name, "bool") != 0 && strcmp(rt->name, "string") != 0 &&
             strcmp(rt->name, "any") != 0 && strcmp(rt->name, "unknown") != 0))
            return 0;
    }
    size_t param_count = toad_func_arg_count(callback);
    if (param_count > arity || param_count > 2) return 0;
    toad_node_t **params = callback.data.function.arg_params;
    for (size_t i = 0; i < param_count; ++i) {
        toad_node_t *p = params ? params[i] : NULL;
        if (!p || p->type != TOAD_NODE_VARIABLE || !p->data.variable.name) return 0;
        size_t len = strlen(p->data.variable.name);
        if (len >= TOAD_FRAME_NAME_BYTES) return 0;
        if (i == 1 && strcmp(sf->param_names[0], p->data.variable.name) == 0) return 0;
        sf->param_names[i] = p->data.variable.name;
        sf->param_lens[i] = len;
        sf->param_types[i] = p->annotation;
    }
    sf->caller = caller;
    sf->definition = callback.data.function.closure_env;
    toad_env_retain(sf->definition);
    sf->parent_scope = sf->definition ? sf->definition : caller;
    sf->body = body;
    sf->returns = body->annotation;
    sf->param_count = param_count;
    sf->can_borrow_params =
        (body->type == TOAD_NODE_BLOCK && body->data.block.is_readonly_body == 1);
    seq_fast_init_frame(sf);
    if (sf->frame.env.aborted) {
        toad_env_free(&sf->frame.env);
        toad_env_release(sf->definition);
        sf->active = 0;
        return 0;
    }
    sf->active = 1;
    return 1;
}

int toad_seq_fast_call(toad_seq_fast_frame_t *sf, const toad_value_t *args, toad_value_t *out) {
    if (!sf->active) return 0;
    toad_env_t *caller = sf->caller;
    for (size_t i = 0; i < sf->param_count; ++i) {
        if (inline_scalar(args[i].type)) {
            if (sf->param_types[i] &&
                !scalar_matches_primitive_contract(sf->param_types[i], args[i]))
                return 0;
        } else if (sf->can_borrow_params && !sf->param_types[i] &&
                   (args[i].type == TOAD_VAL_STRING || toad_value_is_object_like(&args[i]))) {
            /* Safe readonly borrow: body cannot mutate parameters. */
        } else {
            return 0;
        }
    }
    caller->curr_recursion++;
    if (caller->curr_recursion > caller->max_recursion) {
        caller->aborted = 1;
        caller->curr_recursion--;
        *out = toad_val_num(0);
        return 1;
    }
    toad_env_t *local = &sf->frame.env;
    for (size_t i = 0; i < sf->param_count; ++i) {
        if (inline_scalar(args[i].type)) {
            sf->frame.slots[i].entry.value = args[i];
            sf->frame.slots[i].entry.is_borrowed = 0;
        } else {
            sf->frame.slots[i].entry.value = toad_value_borrow(args[i]);
            sf->frame.slots[i].entry.is_borrowed = 1;
        }
        sf->frame.slots[i].entry.uninitialized = 0;
        sf->frame.slots[i].entry.revision++;
    }
    local->curr_recursion = caller->curr_recursion;
    local->curr_loop_iterations = caller->curr_loop_iterations;
    local->curr_nodes = caller->curr_nodes;
    local->aborted = 0;
    local->flow = toad_FLOW_NORMAL;
    local->error_msg[0] = '\0';
    local->error_line = 0;
    local->error_column = 0;

    toad_value_t res = toad_eval(sf->body, local);
    if (local->flow == toad_FLOW_RETURN) {
        res = local->return_value;
        local->return_value = toad_val_num(0);
        local->flow = toad_FLOW_NORMAL;
    }
    if (!local->aborted && local->flow == toad_FLOW_NORMAL && sf->returns) {
        if (!(inline_scalar(res.type) &&
              scalar_matches_primitive_contract(sf->returns, res))) {
            if (!toad_check_value(sf->returns, res, local, sf->body, "Return value")) {
                toad_value_destroy(&res);
                res = toad_val_num(0);
            }
        }
    }

    caller->curr_recursion--;
    caller->curr_loop_iterations = local->curr_loop_iterations;
    caller->curr_nodes = local->curr_nodes;

    int arena_empty = !local->arena.total_allocated && !local->arena.oversize_head &&
                      !local->arena.recycle_head;
    if (local->aborted || local->flow == toad_FLOW_THROW) {
        caller->aborted |= local->aborted;
        if (local->flow == toad_FLOW_THROW) {
            caller->flow = toad_FLOW_THROW;
            toad_value_destroy(&caller->error_value);
            caller->error_value = toad_value_clone_to_env(local->error_value, caller);
            toad_value_destroy(&local->error_value);
        }
        if (local->error_msg[0])
            snprintf(caller->error_msg, sizeof(caller->error_msg), "%s", local->error_msg);
        if (local->error_line) {
            caller->error_line = local->error_line;
            caller->error_column = local->error_column;
        }
        toad_value_destroy(&res);
        *out = toad_val_num(0);
    } else if (inline_scalar(res.type)) {
        *out = res;
    } else if (arena_empty && res.ownership == TOAD_VALUE_OWNED && !res.storage &&
               toad_value_is_object_like(&res)) {
        /* Self-contained owned map/object with no references into local->arena. */
        *out = res;
    } else {
        *out = toad_value_clone_to_env(res, caller);
        toad_value_destroy(&res);
    }

    toad_var_table_t *vars = &sf->frame.vars;
    if (vars->count != sf->param_count || vars->captured || vars->map.initialized ||
        vars->writes || vars->generator || vars->object || vars->free_frames ||
        vars->map_cache || vars->call_cache || vars->vm_scratch || local->funcs || local->modules ||
        local->mod_cache || local->regex_ctx || local->next_closure ||
        !arena_empty ||
        (sf->param_count >= 1 && (sf->frame.slots[0].entry.cell ||
                                  sf->frame.slots[0].entry.contract_pool ||
                                  (!sf->frame.slots[0].entry.is_borrowed &&
                                   !inline_scalar(sf->frame.slots[0].entry.value.type)))) ||
        (sf->param_count >= 2 && (sf->frame.slots[1].entry.cell ||
                                  sf->frame.slots[1].entry.contract_pool ||
                                  (!sf->frame.slots[1].entry.is_borrowed &&
                                   !inline_scalar(sf->frame.slots[1].entry.value.type))))) {
        toad_env_free(local);
        seq_fast_init_frame(sf);
        if (sf->frame.env.aborted) {
            toad_env_free(&sf->frame.env);
            sf->active = 0;
        }
    } else {
        for (size_t i = 0; i < sf->param_count; ++i) {
            sf->frame.slots[i].entry.value = toad_val_num(0);
            sf->frame.slots[i].entry.is_borrowed = 0;
        }
    }
    return 1;
}

void toad_seq_fast_end(toad_seq_fast_frame_t *sf) {
    if (!sf) return;
    if (sf->active) {
        toad_env_t *local = &sf->frame.env;
        toad_var_table_t *vars = &sf->frame.vars;
        if (vars->count != sf->param_count || vars->captured || vars->map.initialized ||
            vars->writes || vars->generator || vars->object || vars->free_frames ||
            vars->map_cache || vars->call_cache || vars->vm_scratch || local->funcs || local->modules ||
            local->mod_cache || local->regex_ctx || local->next_closure ||
            local->arena.total_allocated || local->arena.oversize_head ||
            local->arena.recycle_head) {
            toad_env_free(local);
        } else {
            local->vars = NULL;
        }
        sf->active = 0;
    }
    if (sf->definition) {
        toad_env_release(sf->definition);
        sf->definition = NULL;
    }
}

void toad_env_init_child(toad_env_t *env, toad_env_t *parent) {
    init_child(env, parent, NULL);
}

int toad_env_try_reset_child(toad_env_t *env, toad_env_t *parent) {
    if (!env || !parent || !env->vars) {
        if (env) toad_env_free(env);
        return 0;
    }
    toad_var_table_t *vars = (toad_var_table_t *)env->vars;
    if (vars->count != 0 || vars->captured || vars->map.initialized ||
        vars->writes || vars->generator || vars->object || vars->free_frames ||
        vars->map_cache || vars->call_cache || vars->vm_scratch || vars->owner_class ||
        vars->type_arguments || vars->promise_site ||
        env->funcs || env->modules || env->mod_cache || env->regex_ctx ||
        env->next_closure || env->closure_root || env->ref_count != 0 ||
        mem_pool_total_allocated(&env->arena) > 16384u) {
        toad_env_free(env);
        return 0;
    }
    if (env->arena.total_allocated || env->arena.oversize_head || env->arena.recycle_head)
        mem_reset(&env->arena);
    env->parent = parent;
    env->flow = toad_FLOW_NORMAL;
    env->aborted = 0;
    env->error_msg[0] = '\0';
    env->error_line = 0;
    env->error_column = 0;
    env->last_line = 0;
    env->last_column = 0;
    env->curr_recursion = 0;
    env->curr_loop_iterations = 0;
    env->curr_nodes = 0;
    env->return_value = toad_val_num(0.0);
    env->error_value = (toad_value_t){.type = TOAD_VAL_NULL};
    env->current_class = NULL;
    env->current_method_is_static = 0;
    env->current_method_is_constructor = 0;
    return 1;
}

void toad_env_init_block(toad_env_t *env, toad_env_t *parent) {
    toad_env_init_child(env, parent);
    if (env->vars) ((toad_var_table_t *)env->vars)->block_scope = 1;
}

void toad_env_init(toad_env_t *env) {
    if (env) {
        toad_env_init_storage(env, NULL);

        // Built-in constants (set_constant calls env_set internally)
        toad_env_set_constant(env, "pi", toad_val_num(3.14159265358979323846));
        toad_env_set_constant(env, "e", toad_val_num(2.71828182845904523536));
        toad_env_set_constant(env, "inf", toad_val_num(INFINITY));
        toad_env_set_constant(env, "nan", toad_val_num(NAN));
        toad_env_set_constant(env, "true", toad_val_bool(1));
        toad_env_set_constant(env, "false", toad_val_bool(0));
    }
}

toad_env_t *toad_capture_root(toad_env_t *env) {
    while (env->parent) env = env->parent;
    return env->closure_root ? env->closure_root : env;
}

/* Nested writes copy a changed container back into its binding. Direct
 * writes can replace its first child in place without changing the binding.
 * Watch only that selected slot, for the lifetime of the selection. No
 * borrowed value or table entry is kept across user code. The root already
 * serializes its callback and generator links with the closure-chain lock. */
void toad_watch_collection(toad_env_t *env, toad_write_path_t *path) {
    toad_var_table_t *owner = toad_capture_root(env)->vars;
    toad_closure_chain_acquire();
    path->watching = 1;
    path->watch_link = &owner->writes;
    path->watch_next = owner->writes;
    if (path->watch_next) path->watch_next->watch_link = &path->watch_next;
    owner->writes = path;
    atomic_store_explicit(&owner->has_writes, 1, memory_order_release);
    toad_closure_chain_release();
}

int toad_collection_replaced(const toad_write_path_t *path) {
    toad_closure_chain_acquire();
    int replaced = path->replaced;
    toad_closure_chain_release();
    return replaced;
}

void toad_unwatch_collection(toad_write_path_t *path) {
    toad_closure_chain_acquire();
    *path->watch_link = path->watch_next;
    if (path->watch_next) path->watch_next->watch_link = path->watch_link;
    path->watching = 0;
    toad_closure_chain_release();
}

void toad_note_collection_write(toad_env_t *env, uintptr_t identity, const char *key, size_t index) {
    toad_var_table_t *owner = toad_capture_root(env)->vars;
    if (!atomic_load_explicit(&owner->has_writes, memory_order_acquire)) return;
    toad_closure_chain_acquire();
    for (toad_write_path_t *p = owner->writes; p; p = p->watch_next) {
        const toad_write_step_t *first = p->steps;
        if (first->identity != identity || p->replaced) continue;
        if (key ? first->name && !strcmp(first->name, key) : !first->name && first->index == index)
            p->replaced = 1;
    }
    if (!owner->writes) atomic_store_explicit(&owner->has_writes, 0, memory_order_release);
    toad_closure_chain_release();
}

static int link_snapshot(toad_env_t *root, toad_env_t *scope) {
    toad_closure_chain_acquire();
    toad_var_table_t *owner = root->vars;
    if (!owner || owner->serial == UINT64_MAX) {
        toad_closure_chain_release();
        return 0;
    }
    ((toad_var_table_t *)scope->vars)->serial = ++owner->serial;
    scope->next_closure = root->next_closure;
    scope->closure_root = root;
    scope->ref_count = 1;
    scope->closure_owner_tid = toad_current_tid();
    root->next_closure = scope;
    toad_closure_chain_release();
    return 1;
}

/* Only a marker belonging to the running expression can move a saved
 * value into the ordinary evaluator. Its source node remains immutable.
 * The evaluator visits the selected operands from left to right. */
toad_value_t eval_generator_operand(toad_env_t *env, const toad_node_t *marker) {
    for (toad_env_t *scope = env; scope; scope = scope->parent) {
        toad_var_table_t *vars = scope->vars;
        if (!vars || !vars->generator) continue;
        toad_coroutine_t *g = vars->generator;
        if (g->state != TOAD_CORO_RUNNING || !g->frames) break;
        toad_generator_expression_t *expr = ((toad_generator_frame_t *)g->frames)->expression;
        if (!expr) break;
        while (expr->read < expr->ready) {
            toad_saved_operand_t *slot = &expr->slots[expr->read++];
            if (marker == &slot->marker ||
                (marker == &expr->spread_value && slot->marker.type == TOAD_NODE_SPREAD)) {
                toad_value_t result = slot->value;
                slot->value = (toad_value_t){.type = TOAD_VAL_NULL};
                return result;
            }
        }
        break;
    }
    return throw_error(env, marker, "yield requires a suspended generator operand");
}

/* A generator already owns a heap call frame, with env as the first field.
 * Link that frame directly. Its one chain reference keeps both the frame and
 * the generator header alive while unreachable cycles are being unlinked. */
int toad_env_track_generator(toad_coroutine_t *g) {
    toad_env_t *frame = g->env;
    toad_var_table_t *vars = frame->vars;
    vars->generator = g;
    toad_generator_retain(g);
    if (link_snapshot(toad_capture_root(frame), frame)) return 1;
    vars->generator = NULL;
    toad_generator_release(g);
    return 0;
}

/* Explicit completion detaches the live frame immediately. An abandoned
 * generator is instead detached as part of the collector's candidate set. */
void toad_env_untrack_generator(toad_coroutine_t *g) {
    toad_env_t *frame = g->env;
    toad_closure_chain_acquire();
    toad_env_t **link = &frame->closure_root->next_closure;
    while (*link && *link != frame) link = &(*link)->next_closure;
    if (*link) *link = frame->next_closure;
    frame->next_closure = NULL;
    ((toad_var_table_t *)frame->vars)->generator = NULL;
    toad_closure_chain_release();
}

toad_env_t *toad_env_snapshot_names(toad_env_t *env, const char *const *names,
                                     size_t name_count) {
    if (!env) return NULL;
    toad_env_t *root = toad_capture_root(env);

    toad_env_t *new_env = (toad_env_t *)malloc(sizeof(toad_env_t));
    if (!new_env) return NULL;

    // Initialize with hash table
    toad_env_init_storage(new_env, NULL);
    if (new_env->aborted) {
        toad_env_free(new_env);
        free(new_env);
        return NULL;
    }
    new_env->max_external_value_bytes = env->max_external_value_bytes;
    new_env->eval_node = env->eval_node;
    new_env->exec_script_body = env->exec_script_body;
    new_env->try_fast_expr = env->try_fast_expr;
    new_env->try_fast_expr_user_data = env->try_fast_expr_user_data;

    /* Copy selected variables from env and its parents. When names == NULL the
     * whole environment is copied (class closures, module imports). Closure
     * snapshots pass their free-variable list so repeated closure assignment
     * does not chain-capture the previous closure value. */
    toad_env_t *curr_old = env;
    while (curr_old && (!names || name_count)) {
        if (curr_old->vars) {
            const toad_var_table_t *vars = curr_old->vars;
            for (size_t slot = 0; slot < var_capacity(vars); ++slot) {
                const toad_var_entry_t *entry =
                    var_at(vars, slot);
                if (!entry) continue;
                if (names) {
                    size_t n;
                    for (n = 0; n < name_count; ++n) {
                        if (names[n] && strcmp(names[n], entry->name) == 0) break;
                    }
                    if (n == name_count) continue;
                }
                if (toad_env_has(new_env, entry->name)) continue;
                const toad_var_entry_t *slot_value = binding_slot_const(entry);
                if (slot_value->uninitialized) continue;
                if (!toad_env_bind_local(new_env, entry->name, slot_value->value,
                                         slot_value->is_constant, TOAD_BIND_CLONE)) {
                    toad_env_free(new_env);
                    free(new_env);
                    return NULL;
                }
            }
        }
        curr_old = curr_old->parent;
    }

    if (!link_snapshot(root, new_env)) {
        toad_env_free(new_env);
        free(new_env);
        return NULL;
    }
    return new_env;
}

/* Never borrow a frame or a hash slot past its lifetime. Promotion runs
 * under the context's execution lock. The local entry keeps its old owner
 * until frame exit in case evaluation already borrowed the previous value. */
static int share_binding(toad_env_t *scope, toad_env_t *source,
                         toad_var_entry_t *entry, const char *name) {
    if (!entry->cell) {
        if (entry->contract && !entry->contract_pool &&
            !store_contract(source, entry, name, entry->contract, 0)) return 0;
        toad_cell_t *cell = calloc(1, sizeof(*cell));
        if (!cell) return 0;
        cell->owner = scope->closure_root ? scope->closure_root : toad_capture_root(source);
        cell->refs = 1;
        cell->binding = *entry;
        cell->binding.name = NULL;
        if (source == cell->owner && !entry->is_borrowed) {
            entry->value = (toad_value_t){.type = TOAD_VAL_NULL};
        } else {
            cell->binding.value = toad_value_clone_to_env(entry->value, cell->owner);
            if (cell->owner->aborted) {
                free(cell);
                return 0;
            }
            cell->binding.is_borrowed = 0;
        }
        entry->cell = cell;
        ((toad_var_table_t *)source->vars)->captured = 1;
        entry->contract = NULL;
        entry->contract_pool = NULL;
    }
    if (entry->cell->refs == SIZE_MAX) return 0;
    toad_var_entry_t alias = {.name = strdup(name), .cell = entry->cell,
                              .value.type = TOAD_VAL_NULL};
    if (!ensure_var_map(scope->vars) || !alias.name ||
        hash_map_put(scope->vars, &alias.name, &alias) != STL_OK) {
        free(alias.name);
        return 0;
    }
    ++((toad_var_table_t *)scope->vars)->map_epoch;
    ++entry->cell->refs;
    return 1;
}

/* A method signature names the class/interface that existed at declaration
 * time. Preserve that identity separately from mutable lexical bindings. */
static int capture_signature(toad_env_t *scope, toad_env_t *env,
                             toad_node_t *const *params, size_t count) {
    for (size_t i = 0; i < count; ++i) {
        const toad_node_t *param = params[i];
        const char *name = toad_method_parameter_type(param);
        toad_var_table_t *svars = scope->vars;
        if (!name || (svars->map.size && hash_map_contains(&svars->map, &name))) continue;
        toad_value_t value = toad_env_get(env, name);
        if (value.type == TOAD_VAL_CLASS &&
            !toad_env_bind_local(scope, name, value, 1, TOAD_BIND_CLONE)) return 0;
    }
    return 1;
}

static int capture_class_signatures(toad_env_t *scope, toad_env_t *env, const toad_node_t *node) {
    const toad_node_t *ctor = node->data.class_def.constructor;
    if (ctor && !capture_signature(scope, env, ctor->data.func_def.arg_params,
                                   ctor->data.func_def.arg_count)) return 0;
    for (int is_static = 0; is_static < 2; ++is_static) {
        size_t count = is_static ? node->data.class_def.static_method_count
                                 : node->data.class_def.method_count;
        toad_node_t **methods = is_static ? node->data.class_def.static_methods
                                          : node->data.class_def.methods;
        for (size_t i = 0; i < count; ++i) {
            const toad_node_t *method = methods[i];
            if (method && method->type == TOAD_NODE_METHOD &&
                !capture_signature(scope, env, method->data.method.arg_params,
                                   method->data.method.arg_count)) return 0;
        }
    }
    return 1;
}

toad_env_t *toad_env_new_capture_scope(toad_env_t *env) {
    static const char *const empty[] = {NULL};
    toad_env_t *scope = toad_env_snapshot_names(env, empty, 0);
    if (!scope) return NULL;
    scope->parent = scope->closure_root;
    /* A loaded module, like the root, stays alive until its context is
     * destroyed. Keep private declarations in that lexical namespace. */
    for (toad_env_t *outer = env; outer && outer != scope->closure_root; outer = outer->parent) {
        if (outer->vars && ((toad_var_table_t *)outer->vars)->module_scope) {
            scope->parent = outer;
            break;
        }
    }
    return scope;
}

static int capture_names(toad_env_t *scope, toad_env_t *env, const toad_node_t *node) {
    toad_var_table_t *vars = scope->vars;
    const toad_type_t *args = toad_env_type_arguments(env);
    if (args && !vars->type_arguments &&
        !(vars->type_arguments = toad_type_copy(args, &scope->arena))) return 0;
    if (node->type == TOAD_NODE_CLASS_DEF && !capture_class_signatures(scope, env, node))
        return 0;
    /* Global declarations resolve even forward references at call time. */
    if (env == scope->parent && (eval_named_declaration(node) || node->type == TOAD_NODE_CLASS_DEF))
        return 1;
    mem_pool_t scratch;
    if (mem_init(&scratch, 0) != 0) return 0;
    char **names = node->type == TOAD_NODE_CLASS_DEF
        ? toad_collect_closure_free_vars(node, NULL, 0, &scratch)
        : toad_collect_closure_free_vars(node->data.func_def.body,
            node->data.func_def.arg_params, node->data.func_def.arg_count, &scratch);
    int ok = names != NULL;
    for (size_t i = 0; ok && names[i]; ++i) {
        /* Ordinary methods bind their receiver at the call site. Arrows
         * instead capture the enclosing method's receiver like a local. */
        if (!strcmp(names[i], "this") && node->type != TOAD_NODE_CLASS_DEF &&
            node->data.func_def.body && node->data.func_def.body->type == TOAD_NODE_BLOCK &&
            node->data.func_def.body->data.block.bind_receiver) continue;
        if ((node->type == TOAD_NODE_CLASS_DEF &&
             (strcmp(names[i], "this") == 0 || !strcmp(names[i], node->data.class_def.name))) ||
            var_local(scope->vars, names[i])) continue;
        toad_env_t *source = NULL;
        toad_var_entry_t *entry = toad_env_find_binding(env, names[i], &source);
        if (!entry) continue;
        /* A captured instance retains its class and the prototype chain.
         * The lexical declaring class controls private access and super. */
        if (!strcmp(names[i], "this") && env->current_class &&
            binding_slot(entry)->value.type == TOAD_VAL_INSTANCE)
            scope->current_class = env->current_class;
        /* A self-reference is weak only inside its own declaration group.
         * An escaping child needs an independent owner of the outer group. */
        if (entry->is_borrowed && entry->value.type == TOAD_VAL_FUNCTION &&
            entry->value.data.function.closure_env == source)
            ok = toad_env_bind_local(scope, names[i], entry->value, 1, TOAD_BIND_STORE);
        else
            ok = share_binding(scope, source, entry, names[i]);
    }
    mem_destroy(&scratch);
    return ok;
}

toad_env_t *toad_capture_function(toad_env_t *env, const toad_node_t *node) {
    toad_env_t *scope = toad_env_new_capture_scope(env);
    return scope && capture_names(scope, env, node) ? scope : NULL;
}

/* All functions declared in the same block share one owned syntax arena
 * and one set of captures. Sibling references never own that arena. */
int toad_bind_local_functions(toad_env_t *env, const toad_node_t *block) {
    toad_env_t *scope = toad_env_new_capture_scope(env);
    if (!scope) goto fail;
    for (size_t i = 0; i < block->data.block.count; ++i) {
        const toad_node_t *stmt = block->data.block.statements[i];
        if (!eval_named_declaration(stmt)) continue;
        const char *name = stmt->data.func_def.name;
        toad_node_t *fn = toad_node_copy(stmt, &scope->arena);
        if (!fn || !fn->data.func_def.body) goto fail;
        toad_vm_compile_tree(fn);
        toad_value_t value = {.type = TOAD_VAL_FUNCTION, .ownership = TOAD_VALUE_BORROWED};
        value.data.function.arg_params = fn->data.func_def.arg_params;
        value.data.function.body = fn->data.func_def.body;
        value.data.function.closure_env = scope;
        toad_func_set_meta(&value, fn->data.func_def.arg_count, TOAD_ACCESS_PUBLIC, 0);
        if (!toad_env_bind_local(scope, name, value, 1, TOAD_BIND_BORROW) ||
            !toad_env_bind_local(env, name, value, 1, TOAD_BIND_STORE)) goto fail;
    }
    for (size_t i = 0; i < block->data.block.count; ++i) {
        const toad_node_t *stmt = block->data.block.statements[i];
        if (eval_named_declaration(stmt) && !capture_names(scope, env, stmt)) goto fail;
    }
    return 1;
fail:
    if (!env->aborted) throw_error(env, block, "Failed to capture local function declarations");
    return 0;
}

toad_env_t *toad_env_snapshot(toad_env_t *env) {
    return toad_env_snapshot_names(env, NULL, 0);
}

toad_env_t *toad_env_module_scope(toad_env_t *root) {
    toad_env_t *scope = toad_env_snapshot(root);
    if (scope) {
        ((toad_var_table_t *)scope->vars)->module_scope = 1;
        toad_env_retain(scope);
    }
    return scope;
}

void toad_env_retain(toad_env_t *env) {
    /* Only captured snapshot scopes carry a reference count. Root, child and
     * task-local scopes use ref_count == 0 and are managed by their owners. */
    if (!env) return;
    toad_closure_chain_acquire();
    if (env->ref_count > 0) env->ref_count++;
    toad_closure_chain_release();
}

void toad_env_release(toad_env_t *env) {
    if (!env) return;
    toad_closure_chain_acquire();
    if (env->ref_count <= 0) {
        toad_closure_chain_release();
        return;
    }
    if (--env->ref_count > 0) {

        toad_closure_chain_release();
        return;
    }
    toad_closure_chain_release();

    /* Last reference dropped. The snapshot stays linked with ref_count == 0
     * and is reclaimed by toad_env_sweep_closures() or the final env free.
     * Deferring the actual free keeps the chain mutation on the sweeping
     * thread, which is safe when timer/task callbacks run concurrently. */
}

/* Rebinding a named function or a closure variable inside a loop must
 * release the old scope before the end-of-run sweep. Only unlink that
 * binding, leaving other in-flight temporaries on the owner thread alone. */
void toad_release_function_binding(toad_env_t *scope) {
    if (!scope) return;
    int reclaim = 0;
    toad_closure_chain_acquire();
    if (scope->ref_count > 0 && --scope->ref_count == 1 && scope->closure_root &&
        !scope->is_class_closure && scope->closure_owner_tid == toad_current_tid()) {
        toad_env_t **link = &scope->closure_root->next_closure;
        while (*link && *link != scope) link = &(*link)->next_closure;
        if (*link) {
            *link = scope->next_closure;
            scope->next_closure = NULL;
            reclaim = 1;
        }
    }
    toad_closure_chain_release();
    if (reclaim) {
        toad_env_free(scope);
        free(scope);
    }
}

/* The execution lock protects bindings. The chain lock covers all snapshot
 * references for this trial. Subtract only edges owned by the candidate set.
 * A cell also held by a root, a live frame or another thread is external.
 * Script objects and suspended generators share the same reachability walk.
 * Live calls, tasks and native handles remain roots. No callbacks run here. */

static void toad_var_table_free(toad_var_table_t *vars, toad_release_state_t *state) {
    /* Root teardown precedes the destruction of its suspended frames. */
    while (vars->writes) toad_unwatch_collection(vars->writes);
    for (size_t slot = 0; slot < var_capacity(vars); ++slot) {
        toad_var_entry_t *entry = (toad_var_entry_t *)var_at(vars, slot);
        if (!entry) continue;
        if (slot >= vars->count) free(entry->name);
        release_contract(entry);
        if (!entry->is_borrowed) toad_release_value(&entry->value, state);
        if (entry->cell && --entry->cell->refs == 0) {
            mem_pool_t *previous = state->owner_arena;
            state->owner_arena = &entry->cell->owner->arena;
            release_contract(&entry->cell->binding);
            toad_release_value(&entry->cell->binding.value, state);
            state->owner_arena = previous;
            free(entry->cell);
        }
    }
    if (vars->object) {
        if (vars->object->type == TOAD_VAL_CLASS)
            toad_class_destroy(vars->object->data.class_val.klass);
        else
            toad_instance_destroy(vars->object->data.instance_val.instance);
        mem_buffer_release(vars->object->storage);
    }
    if (vars->owner_class)
        toad_release_value(vars->owner_class, state);
    if (vars->map.initialized) hash_map_raw_destroy_storage(&vars->map);
    free(vars->map_cache);
    vars->map_cache = NULL;
    free(vars->call_cache);
    vars->call_cache = NULL;
    free(vars->vm_scratch);
    vars->vm_scratch = NULL;
    while (vars->free_frames) {
        toad_call_frame_t *next = (toad_call_frame_t *)vars->free_frames->env.parent;
        free(vars->free_frames);
        vars->free_frames = next;
    }
    vars->free_frame_count = 0;
    if (!vars->slots) free(vars);
}

static void toad_env_free_internal(toad_env_t *env, toad_release_state_t *state) {
    if (!env) return;

    mem_pool_t *previous_owner_arena = state->owner_arena;
    state->owner_arena = &env->arena;

    /* Release variable values first. Function values drop their captured
     * scope references here; a snapshot whose last reference was the closure
     * chain is unlinked and freed recursively inside toad_env_release(). */
    if (env->vars) {
        toad_var_table_t *vars = env->vars;
        if (vars->generator) {
            toad_generator_discard(vars->generator);
            vars->generator = NULL;
        }
        toad_var_table_free(env->vars, state);
        env->vars = NULL;
    }

    /* Release script function closure references before the chain sweep. */
    toad_func_t *fcurr = env->funcs;
    while (fcurr) {
        toad_func_t *fnext = fcurr->next;
        free(fcurr->name);
        toad_env_release(fcurr->closure_env);
        free(fcurr);
        fcurr = fnext;
    }
    env->funcs = NULL;

    if (env->modules) {
        free((void *)env->modules);
        env->modules = NULL;
    }
    env->module_count = 0;
    if (env->mod_cache) {
        free(env->mod_cache);
        env->mod_cache = NULL;
    }
    env->mod_cache_count = 0;
    if (env->regex_ctx) {
        toad_regex_ctx_destroy(env->regex_ctx);
        env->regex_ctx = NULL;
    }

    /* Only root scopes and snapshot chains own next_closure links. Ordinary
     * function frames and lexical blocks never touch the global closure lock. */
    toad_env_t *chain = NULL;
    if (!env->parent || env->closure_root) {
        toad_closure_chain_acquire();
        chain = env->next_closure;
        env->next_closure = NULL;
        toad_closure_chain_release();
    }
    toad_env_t *released = NULL;
    while (chain) {
        toad_env_t *next = chain->next_closure;
        chain->next_closure = NULL;
        toad_env_free_internal(chain, state);
        chain->next_closure = released;
        released = chain;
        chain = next;
    }
    while (released) {
        toad_env_t *next = released->next_closure;
        free(released);
        released = next;
    }
    if (env->arena.total_allocated || env->arena.oversize_head || env->arena.recycle_head)
        mem_destroy(&env->arena);
    state->owner_arena = previous_owner_arena;
}

void toad_env_free(toad_env_t *env) {
    toad_release_state_t state;

    memset(&state, 0, sizeof(state));
    toad_env_free_internal(env, &state);
    toad_release_state_destroy(&state);
}

int toad_env_lookup(toad_env_t *env, const char *name, toad_value_t *out) {
    toad_var_entry_t *entry = binding_slot(toad_env_find_binding(env, name, NULL));
    if (!entry) return 0;
    if (inline_scalar(entry->value.type)) {
        *out = entry->value;
        out->ownership = TOAD_VALUE_BORROWED;
        out->storage = NULL;
    } else {
        *out = toad_value_borrow(entry->value);
    }
    return entry->uninitialized ? -1 : 1;
}

toad_value_t toad_env_get(toad_env_t *env, const char *name) {
    toad_value_t value;
    return toad_env_lookup(env, name, &value) > 0 ? value : toad_val_num(0.0);
}

int toad_env_has(toad_env_t *env, const char *name) {
    return toad_env_find_binding(env, name, NULL) != NULL;
}

toad_value_t toad_env_eval_node(const toad_node_t *node, toad_env_t *env) {
    if (env && env->eval_node) return env->eval_node(node, env);
    return toad_eval(node, env);
}

static void toad_registration_chain_free(toad_func_t *head) {
    while (head) {
        toad_func_t *next = head->next;
        free(head->name);
        free(head);
        head = next;
    }
}

toad_registration_status_t toad_env_register_funcs_checked_with_fault(
    toad_env_t *env, const toad_native_registration_t *registrations,
    size_t registration_count, toad_registration_fault_fn should_fail,
    void *fault_user_data) {
    toad_func_t *pending_head = NULL;
    toad_func_t *pending_tail = NULL;
    size_t allocation_index = 0;

    if (!env || (registration_count != 0 && !registrations))
        return TOAD_REGISTRATION_INVALID_ARGUMENT;
    for (size_t i = 0; i < registration_count; ++i) {
        if (!registrations[i].name || !registrations[i].fn ||
            (registrations[i].flags & ~TOAD_NATIVE_FLAG_MASK) != 0u)
            return TOAD_REGISTRATION_INVALID_ARGUMENT;
        if (toad_env_has_func(env, registrations[i].name))
            return TOAD_REGISTRATION_CONFLICT;
        for (size_t j = 0; j < i; ++j) {
            if (strcmp(registrations[i].name, registrations[j].name) == 0)
                return TOAD_REGISTRATION_CONFLICT;
        }
    }

    for (size_t i = 0; i < registration_count; ++i) {
        size_t name_size = strlen(registrations[i].name);
        toad_func_t *new_func;
        char *owned_name;

        if (should_fail && should_fail(allocation_index, fault_user_data))
            new_func = NULL;
        else
            new_func = (toad_func_t *)malloc(sizeof(*new_func));
        allocation_index++;
        if (!new_func) {
            toad_registration_chain_free(pending_head);
            return TOAD_REGISTRATION_OUT_OF_MEMORY;
        }
        memset(new_func, 0, sizeof(*new_func));

        if (name_size == SIZE_MAX ||
            (should_fail && should_fail(allocation_index, fault_user_data)))
            owned_name = NULL;
        else
            owned_name = (char *)malloc(name_size + 1);
        allocation_index++;
        if (!owned_name) {
            free(new_func);
            toad_registration_chain_free(pending_head);
            return TOAD_REGISTRATION_OUT_OF_MEMORY;
        }
        memcpy(owned_name, registrations[i].name, name_size + 1);

        new_func->name = owned_name;
        new_func->is_script = 0;
        new_func->access_level = TOAD_ACCESS_PUBLIC;
        new_func->data.native.fn = registrations[i].fn;
        new_func->data.native.user_data = registrations[i].user_data;
        new_func->data.native.flags = registrations[i].flags;
        new_func->next = pending_head;
        pending_head = new_func;
        if (!pending_tail) pending_tail = new_func;
    }

    if (pending_tail) {
        pending_tail->next = env->funcs;
        env->funcs = pending_head;
        env->structure_epoch++;
    }
    return TOAD_REGISTRATION_OK;
}

toad_registration_status_t toad_env_register_funcs_checked(
    toad_env_t *env, const toad_native_registration_t *registrations,
    size_t registration_count) {
    return toad_env_register_funcs_checked_with_fault(
        env, registrations, registration_count, NULL, NULL);
}

void toad_env_register_func(toad_env_t *env, const char *name, toad_native_fn fn, void *user_data) {
    if (!env || !name || !fn) return;
    toad_func_t *new_func = (toad_func_t*)calloc(1, sizeof(toad_func_t));
    if (!new_func) return;
    new_func->name = strdup(name);
    if (!new_func->name) {
        free(new_func);
        return;
    }
    new_func->is_script = 0;
    new_func->access_level = TOAD_ACCESS_PUBLIC;
    new_func->data.native.fn = fn;
    new_func->data.native.user_data = user_data;
    new_func->data.native.flags = TOAD_NATIVE_FLAG_NONE;
    new_func->next = env->funcs;
    env->funcs = new_func;
    env->structure_epoch++;
}

int toad_env_has_func(toad_env_t *env, const char *name) {
    if (!env || !name) return 0;
    for (toad_env_t *curr_env = env; curr_env; curr_env = curr_env->parent) {
        for (toad_func_t *f = curr_env->funcs; f; f = f->next) {
            if (f->name && strcmp(f->name, name) == 0) return 1;
        }
    }
    return 0;
}

void toad_env_set_constant(toad_env_t *env, const char *name, toad_value_t value) {
    (void)toad_env_bind_constant(env, name, value);
}

void toad_env_add_module(toad_env_t *env, const toad_module_t *mod) {
    if (!env || !mod) return;
    size_t new_count;
    size_t bytes;
    if (!toad_size_add(env->module_count, 1, &new_count) ||
        !toad_size_mul(new_count, sizeof(toad_module_t *), &bytes)) return;
    const toad_module_t **new_arr = (const toad_module_t **)realloc(
        (void *)env->modules, bytes);
    if (!new_arr) return;
    new_arr[env->module_count] = mod;
    env->modules = new_arr;
    env->module_count = new_count;

    /* Invalidate sorted cache — will be rebuilt on next call */
    if (env->mod_cache) { free(env->mod_cache); env->mod_cache = NULL; }
    env->mod_cache_count = 0;
    env->structure_epoch++;
}

// Error throwing helper (Phase 2)
toad_value_t throw_error(toad_env_t *env, const toad_node_t *node, const char *fmt, ...) {
    if (!env) return toad_val_num(0);

    va_list args;
    va_start(args, fmt);
    vsnprintf(env->error_msg, sizeof(env->error_msg), fmt, args);
    va_end(args);

    env->error_line = node ? node->line : env->last_line;
    env->error_column = node ? node->column : env->last_column;
    env->flow = toad_FLOW_THROW;
    env->error_value = toad_val_str(vstr_from_cstr(env->error_msg));

    return toad_val_num(0);
}

// Type name helper (Phase 2)
const char* type_name(int type) {
    switch (type) {
        case TOAD_VAL_NUMBER: return "number";
        case TOAD_VAL_INTEGER: return "int64";
        case TOAD_VAL_BOOL: return "bool";
        case TOAD_VAL_STRING: return "string";
        case TOAD_VAL_BYTES: return "bytes";
        case TOAD_VAL_VECTOR: return "vector";
        case TOAD_VAL_MAP: return "map";
        case TOAD_VAL_OBJECT: return "object";
        case TOAD_VAL_NULL: return "null";
        case TOAD_VAL_LIST: return "list";
        case TOAD_VAL_SET: return "set";
        case TOAD_VAL_FUNCTION: return "function";
        case TOAD_VAL_COROUTINE: return "generator";
        case TOAD_VAL_CLASS: return "class";
        case TOAD_VAL_INSTANCE: return "instance";
        case TOAD_VAL_BOUND_METHOD: return "bound_method";
        case TOAD_VAL_UUID: return "uuid";
        case TOAD_VAL_DATETIME: return "datetime";
        case TOAD_VAL_DATE: return "date";
        case TOAD_VAL_TIME: return "time";
        case TOAD_VAL_DURATION: return "duration";
        case TOAD_VAL_DECIMAL: return "decimal";
        case TOAD_VAL_BIGINT: return "bigint";
        case TOAD_VAL_MONEY: return "money";
        case TOAD_VAL_ENUM: return "enum";
        case TOAD_VAL_FLAGS: return "flags";
        case TOAD_VAL_OFFSET_DATETIME: return "offset_datetime";
        case TOAD_VAL_TYPED_ARRAY: return "typed_array";
        default: return "unknown";
    }
}

// Convert value to double (handles INTEGER and NUMBER)
double val_to_double(toad_value_t val) {
    if (val.type == TOAD_VAL_INTEGER) return (double)val.data.integer;
    if (val.type == TOAD_VAL_NUMBER) return val.data.number;
    if (val.type == TOAD_VAL_BOOL) return val.data.boolean ? 1.0 : 0.0;
    return 0.0;
}

int values_match(toad_value_t lhs, toad_value_t rhs) {
    int lhs_numeric = (lhs.type == TOAD_VAL_NUMBER || lhs.type == TOAD_VAL_INTEGER);
    int rhs_numeric = (rhs.type == TOAD_VAL_NUMBER || rhs.type == TOAD_VAL_INTEGER);

    if (lhs_numeric && rhs_numeric)
        return fabs(val_to_double(lhs) - val_to_double(rhs)) < 1e-9;
    if (lhs.type == TOAD_VAL_BOOL && rhs.type == TOAD_VAL_BOOL)
        return lhs.data.boolean == rhs.data.boolean;
    if (lhs.type == TOAD_VAL_STRING && rhs.type == TOAD_VAL_STRING)
        return vstr_eq(lhs.data.string, rhs.data.string);
    if (lhs.type == TOAD_VAL_BYTES && rhs.type == TOAD_VAL_BYTES)
        return lhs.data.bytes.len == rhs.data.bytes.len &&
               (lhs.data.bytes.len == 0 ||
                memcmp(lhs.data.bytes.data, rhs.data.bytes.data, lhs.data.bytes.len) == 0);
    if (lhs.type == TOAD_VAL_UUID && rhs.type == TOAD_VAL_UUID)
        return memcmp(lhs.data.uuid, rhs.data.uuid, sizeof(lhs.data.uuid)) == 0;
    if (lhs.type == TOAD_VAL_DATETIME && rhs.type == TOAD_VAL_DATETIME)
        return memcmp(&lhs.data.datetime, &rhs.data.datetime, sizeof(lhs.data.datetime)) == 0;
    if (lhs.type == TOAD_VAL_OFFSET_DATETIME && rhs.type == TOAD_VAL_OFFSET_DATETIME)
        return lhs.data.offset_datetime.offset_minutes == rhs.data.offset_datetime.offset_minutes &&
               memcmp(&lhs.data.offset_datetime.datetime, &rhs.data.offset_datetime.datetime,
                      sizeof(lhs.data.offset_datetime.datetime)) == 0;
    if (lhs.type == TOAD_VAL_DATE && rhs.type == TOAD_VAL_DATE)
        return lhs.data.date.year == rhs.data.date.year &&
               lhs.data.date.month == rhs.data.date.month &&
               lhs.data.date.day == rhs.data.date.day;
    if (lhs.type == TOAD_VAL_TIME && rhs.type == TOAD_VAL_TIME)
        return lhs.data.time.hour == rhs.data.time.hour &&
               lhs.data.time.minute == rhs.data.time.minute &&
               lhs.data.time.second == rhs.data.time.second &&
               lhs.data.time.millisecond == rhs.data.time.millisecond;
    if (lhs.type == TOAD_VAL_DURATION && rhs.type == TOAD_VAL_DURATION)
        return lhs.data.duration_ms == rhs.data.duration_ms;
    if (lhs.type == TOAD_VAL_DECIMAL && rhs.type == TOAD_VAL_DECIMAL) {
        toad_decimal_t l = lhs.data.decimal;
        toad_decimal_t r = rhs.data.decimal;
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
        return l.mantissa == r.mantissa && l.scale == r.scale;
    }
    if (lhs.type == TOAD_VAL_BIGINT && rhs.type == TOAD_VAL_BIGINT)
        return vstr_eq(lhs.data.bigint.text, rhs.data.bigint.text);
    if (lhs.type == TOAD_VAL_MONEY && rhs.type == TOAD_VAL_MONEY)
        return lhs.data.money.amount.mantissa == rhs.data.money.amount.mantissa &&
               lhs.data.money.amount.scale == rhs.data.money.amount.scale &&
               memcmp(lhs.data.money.currency, rhs.data.money.currency, 4) == 0;
    if ((lhs.type == TOAD_VAL_ENUM || lhs.type == TOAD_VAL_FLAGS) && lhs.type == rhs.type)
        return lhs.data.enum_val.value == rhs.data.enum_val.value &&
               vstr_eq(toad_enum_type_name(lhs), toad_enum_type_name(rhs));
    if (lhs.type == TOAD_VAL_NULL && rhs.type == TOAD_VAL_NULL)
        return 1;

    return lhs.type == rhs.type;
}

static int bind_map_receiver(toad_env_t *local, const mc_ctx_t *mc) {
    /* A named object and its methods share a binding cell. A temporary
     * expression, or a receiver replaced during argument evaluation, has
     * its own value for this call and any arrows that escape from it. */
    if (mc->receiver_revision && mc->obj_node) {
        const char *name = mc->obj_node->type == TOAD_NODE_THIS ? "this" :
                            mc->obj_node->data.variable.name;
        toad_env_t *source = NULL;
        toad_var_entry_t *entry = toad_env_find_binding(mc->env, name, &source);
        toad_var_entry_t *slot = binding_slot(entry);
        if (slot && slot->revision == mc->receiver_revision)
            return share_binding(local, source, entry, "this");
    }
    return toad_env_bind_local(local, "this", mc->obj, 0, TOAD_BIND_CLONE);
}

/* A synchronous method borrows the receiver's concrete arguments. Captured
 * scopes and suspended generators must own any types that outlive a call.
 * A generic method can shadow a class parameter with the same spelling. */
static int bind_frame_types(toad_env_t *frame, toad_env_t *caller, const toad_node_t *body,
                            const toad_node_t *site, toad_instance_t *receiver,
                            const toad_class_t *owner, int generator, toad_type_t *local_type) {
    const toad_type_t *instance = toad_instance_arguments_for(receiver, owner);
    const toad_type_t *types = site && body && body->type_args ? site->type_args : NULL;
    if (!instance && !types) return 1;
    toad_var_table_t *vars = frame->vars;
    const toad_type_t *outer = toad_env_type_arguments(frame->parent);
    if (types && !types->key) return 0;
    if (!outer && !generator && (!types || !toad_type_needs_bindings(types))) {
        /* A synchronous call keeps the caller's syntax and receiver alive.
         * Closures copy this view in capture_names before it can escape. */
        if (!types) {
            vars->type_arguments = instance;
            return 1;
        }
        /* A structural signature may spell its local parameters differently
         * from the implementation. Only the positions cross this boundary. */
        if (!types->next && !body->type_args->next) {
            *local_type = *types;
            local_type->key = body->type_args->name;
            local_type->next = (toad_type_t *)instance;
            vars->type_arguments = local_type;
            return 1;
        }
        if (!instance) {
            const toad_type_t *formal = body->type_args, *argument = types;
            while (formal && argument && argument->key && !strcmp(formal->name, argument->key)) {
                formal = formal->next;
                argument = argument->next;
            }
            if (!formal && !argument) {
                vars->type_arguments = types;
                return 1;
            }
        }
    }
    toad_type_t *head = NULL, **tail = &head;
    if (types) {
        head = toad_copy_type_arguments(types, caller, &frame->arena);
        if (!head) return 0;
        const toad_type_t *formal = body->type_args;
        while (*tail && formal) {
            (*tail)->key = formal->name;
            formal = formal->next;
            tail = &(*tail)->next;
        }
        if (*tail || formal) return 0;
    }
    if (instance && generator) {
        instance = toad_type_copy(instance, &frame->arena);
        if (!instance) return 0;
    }
    const toad_type_t *groups[] = {instance, outer};
    for (size_t i = 0; i < 2; ++i) {
        for (const toad_type_t *src = groups[i]; src; src = src->next) {
            const toad_type_t *p = head;
            while (p && (strcmp(p->key, src->key) ||
                         ((p->qualifiers ^ src->qualifiers) & TOAD_CLASS_PARAMETER))) p = p->next;
            if (p) continue;
            *tail = MEM_ALLOC(&frame->arena, toad_type_t);
            if (!*tail) return 0;
            **tail = *src;
            tail = &(*tail)->next;
            *tail = NULL;
        }
    }
    vars->type_arguments = head;
    return 1;
}

static toad_call_frame_t *acquire_call_frame(toad_env_t *caller_env, int allow_pool) {
    if (allow_pool && caller_env) {
        toad_env_t *root = toad_capture_root(caller_env);
        toad_var_table_t *rvars = root ? (toad_var_table_t *)root->vars : NULL;
        if (rvars && rvars->free_frames) {
            toad_call_frame_t *frame = rvars->free_frames;
            rvars->free_frames = (toad_call_frame_t *)frame->env.parent;
            --rvars->free_frame_count;
            return frame;
        }
    }
    return malloc(sizeof(toad_call_frame_t));
}

static void release_call_frame(toad_env_t *caller_env, toad_call_frame_t *frame) {
    if (!frame) return;
    if (caller_env) {
        toad_env_t *root = toad_capture_root(caller_env);
        toad_var_table_t *rvars = root ? (toad_var_table_t *)root->vars : NULL;
        if (rvars && rvars->free_frame_count < TOAD_MAX_FREE_FRAMES) {
            frame->env.parent = (toad_env_t *)rvars->free_frames;
            rvars->free_frames = frame;
            ++rvars->free_frame_count;
            return;
        }
    }
    free(frame);
}

toad_env_t *eval_alloc_block_scope(toad_env_t *parent) {
    toad_call_frame_t *frame = acquire_call_frame(parent, 1);
    if (!frame) return NULL;
    toad_env_t *child = &frame->env;
    init_child(child, parent, frame);
    if (child->vars) ((toad_var_table_t *)child->vars)->block_scope = 1;
    child->current_class = parent->current_class;
    child->current_method_is_constructor = parent->current_method_is_constructor;
    child->current_method_is_static = parent->current_method_is_static;
    child->curr_recursion = parent->curr_recursion;
    child->curr_loop_iterations = parent->curr_loop_iterations;
    child->curr_nodes = parent->curr_nodes;
    return child;
}

static void release_frame_env(toad_env_t *parent, toad_call_frame_t *frame) {
    toad_env_t *env = &frame->env;
    toad_var_table_t *vars = env->vars;
    if (vars && !vars->captured && !vars->map.initialized && !vars->writes &&
        !vars->generator && !vars->object && !vars->free_frames && !vars->map_cache &&
        !vars->call_cache && !vars->vm_scratch && !env->funcs && !env->modules && !env->mod_cache && !env->regex_ctx &&
        !env->next_closure &&
        !env->arena.total_allocated && !env->arena.oversize_head && !env->arena.recycle_head) {
        int fast = 1;
        for (size_t i = 0; i < vars->count; ++i) {
            toad_var_entry_t *e = &vars->slots[i].entry;
            if (e->cell || e->contract_pool ||
                (!e->is_borrowed && !inline_scalar(e->value.type))) {
                fast = 0;
                break;
            }
        }
        if (fast) {
            env->vars = NULL;
            release_call_frame(parent, frame);
            return;
        }
    }
    toad_env_free(env);
    release_call_frame(parent, frame);
}

void eval_free_block_scope(toad_env_t *parent, toad_env_t *child) {
    if (!child) return;
    release_frame_env(parent, (toad_call_frame_t *)child);
}

toad_value_t eval_call_frame(toad_func_t *func, size_t argc, toad_value_t *args,
                             toad_env_t *parent_env, toad_env_t *caller_env,
                             toad_instance_t *receiver, const mc_ctx_t *map_receiver,
                             const toad_node_t *site) {
    toad_value_t zero = { .type = TOAD_VAL_NUMBER, .data.number = 0.0 };
    size_t frame_bytes;
    int frame_entered = 0;
    if (!func || !func->is_script || !parent_env || !caller_env) return zero;

    if (!map_receiver && !caller_env->exec_script_body &&
        func->data.script.body && func->data.script.body->type == TOAD_NODE_BLOCK &&
        func->data.script.body->data.block.bytecode &&
        ((!receiver && !func->owner_class) ||
         (receiver && func->owner_class && !func->is_static_method))) {
        toad_value_t vm_out;
        if (toad_vm_exec_func(func->data.script.body->data.block.bytecode, func,
                              receiver, site ? site->type_args : NULL,
                              argc, args, caller_env, &vm_out))
            return vm_out;
    }

    if (argc > (SIZE_MAX - sizeof(toad_call_frame_t)) / sizeof(toad_value_t)) {
        caller_env->aborted = 1;
        return zero;
    }
    frame_bytes = sizeof(toad_call_frame_t) + argc * sizeof(toad_value_t);
    if (caller_env->safe_point) {
        if (func->data.script.body && func->data.script.body->line > 0) {
            caller_env->last_line = func->data.script.body->line;
            caller_env->last_column = func->data.script.body->column;
        }
        if (caller_env->safe_point(caller_env->safe_point_user_data,
                                   TOAD_SAFE_POINT_FUNCTION_ENTER, frame_bytes) != 0) {
            caller_env->aborted = 1;
            return zero;
        }
        frame_entered = 1;
    }

    caller_env->curr_recursion++;
    if (caller_env->curr_recursion > caller_env->max_recursion) {
        caller_env->aborted = 1;
        caller_env->curr_recursion--;
        if (frame_entered)
            (void)caller_env->safe_point(caller_env->safe_point_user_data,
                                         TOAD_SAFE_POINT_FUNCTION_LEAVE, frame_bytes);
        return zero;
    }

    int generator = func->data.script.body && func->data.script.body->type == TOAD_NODE_BLOCK &&
                    func->data.script.body->data.block.is_generator;
    toad_call_frame_t *frame = acquire_call_frame(caller_env, !generator);
    if (!frame) {
        caller_env->aborted = 1;
        caller_env->curr_recursion--;
        if (frame_entered)
            (void)caller_env->safe_point(caller_env->safe_point_user_data,
                                         TOAD_SAFE_POINT_FUNCTION_LEAVE, frame_bytes);
        return zero;
    }

    int ro_mode = (!generator && !map_receiver && func->data.script.body &&
                   func->data.script.body->type == TOAD_NODE_BLOCK)
        ? func->data.script.body->data.block.is_readonly_body : 0;

    /* The function may be rebound by a nested script while its body runs.
     * Pure readonly bodies (ro_mode == 1) execute no assignments or calls. */
    toad_env_t *definition = func->closure_env;
    int retained_definition = (definition != NULL && ro_mode != 1);
    if (retained_definition) toad_env_retain(definition);
    if (definition) parent_env = definition;
    toad_env_t *local_env = &frame->env;
    init_child(local_env, parent_env, frame);
    /* A suspended method may outlive both the call and its receiver binding. */
    if (receiver) {
        if (generator) {
            toad_env_set_local(local_env, "this", toad_val_instance(receiver));
        } else {
            toad_frame_slot_t *slot = &frame->slots[frame->vars.count++];
            memcpy(slot->name, "this", 5);
            slot->entry = (toad_var_entry_t){
                .name = slot->name,
                .value = toad_val_instance(receiver),
                .is_borrowed = 1,
                .revision = 1
            };
        }
    }
    local_env->eval_node = caller_env->eval_node ? caller_env->eval_node : parent_env->eval_node;
    local_env->exec_script_body =
        caller_env->exec_script_body ? caller_env->exec_script_body : parent_env->exec_script_body;
    local_env->try_fast_expr = caller_env->try_fast_expr ? caller_env->try_fast_expr : parent_env->try_fast_expr;
    local_env->try_fast_expr_user_data = caller_env->try_fast_expr ? caller_env->try_fast_expr_user_data : parent_env->try_fast_expr_user_data;
    local_env->safe_point = caller_env->safe_point;
    local_env->safe_point_user_data = caller_env->safe_point_user_data;
    local_env->current_class = func->owner_class ? func->owner_class : parent_env->current_class;
    local_env->current_method_is_static =
        func->owner_class ? func->is_static_method : parent_env->current_method_is_static;
    local_env->current_method_is_constructor =
        func->owner_class && !func->is_static_method && func->name &&
        strcmp(func->name, "constructor") == 0;
    local_env->max_recursion = caller_env->max_recursion;
    local_env->curr_recursion = caller_env->curr_recursion;
    local_env->max_loop_iterations = caller_env->max_loop_iterations;
    local_env->curr_loop_iterations = caller_env->curr_loop_iterations;
    local_env->max_nodes = caller_env->max_nodes;
    local_env->curr_nodes = caller_env->curr_nodes;

    toad_node_t **params = func->data.script.arg_params;
    size_t param_count = func->data.script.arg_count;
    int is_variadic = 0;
    if (param_count > 0 && params && params[param_count - 1] &&
        params[param_count - 1]->type == TOAD_NODE_SPREAD) {
        is_variadic = 1;
    }

    size_t std_args = is_variadic ? (param_count - 1) : param_count;
    toad_value_t *snapshot = NULL;
    toad_value_t result = zero;
    toad_value_t local_result;
    toad_value_t asserted;
    int assertion_bound = 0;
    int predicate_matches = -1;
    const toad_type_t *returns = func->data.script.body ? func->data.script.body->annotation : NULL;
    if (local_env->aborted) goto finish_call;
    toad_type_t local_type;
    if (!bind_frame_types(local_env, caller_env, func->data.script.body, site, receiver,
                          func->owner_class, generator, &local_type)) {
        throw_error(local_env, func->data.script.body, "Cannot bind generic type arguments");
        goto finish_call;
    }
    toad_type_t return_view;
    if (returns && !(returns = toad_bind_contract(returns, local_env, &local_env->arena,
                                                  generator ? NULL : &return_view))) {
        throw_error(local_env, func->data.script.body, "Cannot resolve generic return type");
        goto finish_call;
    }
    if (map_receiver && !bind_map_receiver(local_env, map_receiver)) {
        if (!local_env->aborted)
            throw_error(local_env, func->data.script.body, "Cannot bind method receiver");
        goto finish_call;
    }
    int typed = returns != NULL;
    if (!typed && (argc != std_args || is_variadic)) {
        for (size_t i = 0; params && i < param_count; ++i)
            if (params[i] && params[i]->annotation) {
                typed = 1;
                break;
            }
    }
    if (typed && !is_variadic && argc > param_count) {
        throw_error(local_env,func->data.script.body,"Type error: too many arguments");
        goto finish_call;
    }
    int can_borrow_params = ro_mode == 1 ||
        (ro_mode == 2 && func->name && strcmp(func->name, "<function>") != 0);
    if (can_borrow_params) {
        for (size_t k = 0; k < argc; ++k) {
            if (args[k].type == TOAD_VAL_INSTANCE || args[k].type == TOAD_VAL_CLASS) {
                can_borrow_params = 0;
                break;
            }
        }
    }
    toad_type_t param_views[TOAD_FRAME_SLOTS];
    for (size_t i = 0; i < std_args; ++i) {
        toad_node_t *param = params ? params[i] : NULL;
        toad_node_t *binding_param = param;
        if (!binding_param) continue;
        if (!generator && !snapshot && i < argc && binding_param->type == TOAD_NODE_VARIABLE &&
            !toad_is_assertion(returns) && frame->vars.count < TOAD_FRAME_SLOTS) {
            const char *pname = binding_param->data.variable.name;
            if (inline_scalar(args[i].type) && pname &&
                (!param->annotation ||
                 scalar_matches_primitive_contract(param->annotation, args[i]))) {
                size_t plen = strlen(pname);
                if (plen < TOAD_FRAME_NAME_BYTES) {
                    int dup = 0;
                    for (size_t k = 0; k < frame->vars.count; ++k) {
                        if (frame->slots[k].name[0] == pname[0] &&
                            strcmp(frame->slots[k].name, pname) == 0) {
                            dup = 1;
                            break;
                        }
                    }
                    if (!dup) {
                        if (toad_is_predicate(returns) &&
                            (size_t)returns->result->literal.integer == i)
                            predicate_matches = toad_type_accepts(returns->children, args[i], local_env);
                        toad_frame_slot_t *slot = &frame->slots[frame->vars.count++];
                        memcpy(slot->name, pname, plen + 1);
                        slot->entry = (toad_var_entry_t){
                            .name = slot->name,
                            .value = args[i],
                            .contract = param->annotation,
                            .revision = 1
                        };
                        continue;
                    }
                }
            } else if (pname &&
                       (inline_scalar(args[i].type) ||
                        (can_borrow_params &&
                         (args[i].type == TOAD_VAL_STRING ||
                          toad_value_is_object_like(&args[i]))))) {
                size_t plen = strlen(pname);
                if (plen < TOAD_FRAME_NAME_BYTES) {
                    int dup = 0;
                    for (size_t k = 0; k < frame->vars.count; ++k) {
                        if (frame->slots[k].name[0] == pname[0] &&
                            strcmp(frame->slots[k].name, pname) == 0) {
                            dup = 1;
                            break;
                        }
                    }
                    if (!dup) {
                        toad_type_t *pview = (!generator && i < TOAD_FRAME_SLOTS) ? &param_views[i] : NULL;
                        const toad_type_t *contract = toad_bind_contract(
                            param->annotation, local_env, &local_env->arena, pview);
                        if (param->annotation && !contract) {
                            throw_error(local_env, param, "Cannot resolve generic parameter type");
                            goto finish_call;
                        }
                        if (contract && !(param->optional_parameter && args[i].type == TOAD_VAL_NULL) &&
                            !toad_check_value(contract, args[i], local_env, param, "Parameter"))
                            goto finish_call;
                        int is_scalar = inline_scalar(args[i].type);
                        if (is_scalar || !contract || args[i].type == TOAD_VAL_STRING ||
                            !toad_type_needs_object_materialize(contract, local_env)) {
                            if (toad_is_predicate(returns) &&
                                (size_t)returns->result->literal.integer == i)
                                predicate_matches = toad_type_accepts(returns->children, args[i], local_env);
                            toad_frame_slot_t *slot = &frame->slots[frame->vars.count++];
                            memcpy(slot->name, pname, plen + 1);
                            slot->entry = (toad_var_entry_t){
                                .name = slot->name,
                                .value = is_scalar ? args[i] : toad_value_borrow(args[i]),
                                .is_borrowed = is_scalar ? 0 : 1,
                                .contract = contract,
                                .revision = 1
                            };
                            continue;
                        }
                    }
                }
            }
        }
        const toad_type_t *contract = toad_bind_contract(param->annotation, local_env, &local_env->arena, NULL);
        if (param->annotation && !contract) {
            throw_error(local_env, param, "Cannot resolve generic parameter type");
            goto finish_call;
        }
        toad_value_t val = zero;
        toad_node_t *fallback = NULL;
        if (binding_param->type == TOAD_NODE_ASSIGNMENT)
            fallback = binding_param->data.assignment.value;
        if (binding_param->type == TOAD_NODE_DESTRUCTURING_ASSIGNMENT) {
            fallback = binding_param->data.destructuring.value;
            binding_param = binding_param->data.destructuring.targets;
        }
        int use_default = i >= argc && fallback;
        if (i < argc) {
            /* A default inside a pattern may replace its source or a later
             * argument before the next binding is read. Capture the suffix
             * once, keeping the ordinary positional call allocation-free. */
            if (!snapshot && binding_param->type != TOAD_NODE_ASSIGNMENT &&
                binding_param->type != TOAD_NODE_VARIABLE) {
                snapshot = calloc(argc, sizeof(*snapshot));
                if (!snapshot) {
                    throw_error(local_env, param, "Cannot snapshot destructuring arguments");
                    goto finish_call;
                }
                for (size_t j = i; j < argc; ++j)
                    if (toad_value_copy_to_env(args[j], local_env, &snapshot[j]) != 0)
                        goto finish_call;
                args = snapshot;
            }
            val = snapshot ? toad_value_borrow(args[i]) :
                  generator ? toad_value_clone_to_env(args[i], local_env) : args[i];
            if (local_env->aborted) goto finish_call;
        } else if (use_default) {
            val = toad_env_eval_node(fallback, local_env);
            if (local_env->aborted || local_env->flow != toad_FLOW_NORMAL) {
                result = val;
                goto finish_call;
            }
        }

        if (i >= argc && !use_default) {
            if (param->optional_parameter) val = (toad_value_t){.type = TOAD_VAL_NULL};
            else if (typed) {
                throw_error(local_env,param,"Type error: missing required argument %zu", i+1);
                goto finish_call;
            }
        }
        if (contract && !(param->optional_parameter && val.type == TOAD_VAL_NULL) &&
            !toad_check_value(contract,val,local_env,param,"Parameter")) {
            if (use_default || generator) toad_value_destroy(&val);
            goto finish_call;
        }
        /* Predicates classify on entry. An assertion can initialize
         * fields, so check the original argument after a normal exit.
         * Rebinding a local parameter cannot change the subject. */
        if (toad_is_guard(returns) && (size_t)returns->result->literal.integer == i) {
            if (toad_is_assertion(returns) && !generator) {
                asserted = toad_value_retain(val);
                assertion_bound = 1;
            } else if (toad_is_predicate(returns)) {
                predicate_matches = toad_type_accepts(returns->children, val, local_env);
            }
        }
        if (binding_param->type == TOAD_NODE_ASSIGNMENT) {
            toad_env_set_local(local_env, binding_param->data.assignment.name, val);
        } else if (binding_param->type == TOAD_NODE_VARIABLE) {
            toad_env_set_local(local_env, binding_param->data.variable.name, val);
        } else {
            eval_destructure_param(binding_param, val, local_env, contract);
        }
        if (contract && (binding_param->type == TOAD_NODE_VARIABLE ||
                                  binding_param->type == TOAD_NODE_ASSIGNMENT)) {
            const char *key = binding_param->type == TOAD_NODE_VARIABLE ?
                binding_param->data.variable.name : binding_param->data.assignment.name;
            annotate_binding(local_env, key, contract, 1);
        }
        /* Storage in the call arena may have transferred to the binding.
         * Containers and function values have independent local owners. */
        if ((use_default || generator) &&
            (toad_value_is_object_like(&val) || val.type == TOAD_VAL_LIST ||
             val.type == TOAD_VAL_SET || val.type == TOAD_VAL_FUNCTION ||
             val.type == TOAD_VAL_COROUTINE || toad_is_oop_value(val.type)))
            toad_value_destroy(&val);
        if (local_env->aborted || local_env->flow != toad_FLOW_NORMAL) goto finish_call;
    }

    if (is_variadic) {
        size_t rest_sz = (argc > std_args) ? (argc - std_args) : 0;
        if (params[param_count-1]->annotation) {
            const toad_type_t *item = params[param_count-1]->annotation->children;
            for (size_t i=0; i<rest_sz; ++i)
                if (!toad_check_value(item,args[std_args+i],local_env,params[param_count-1],"Rest argument"))
                    goto finish_call;
        }
        /* The argument array stays valid until the call returns. Binding
         * the rest parameter takes the one independent container copy. */
        toad_value_t rest = toad_val_list_ex(rest_sz ? args + std_args : NULL, rest_sz, 0);
        toad_node_t *param = params[param_count - 1];
        eval_destructure(param, toad_value_borrow(rest), local_env, 0);
        if (param->annotation && param->data.spread.child &&
            param->data.spread.child->type == TOAD_NODE_VARIABLE)
            annotate_binding(local_env, param->data.spread.child->data.variable.name,
                             param->annotation, 1);
    }

    if (snapshot) {
        toad_values_destroy(snapshot, argc);
        free(snapshot);
        snapshot = NULL;
    }
    if (local_env->aborted || local_env->flow != toad_FLOW_NORMAL) goto finish_call;
    const toad_node_t *body = func->data.script.body;
    if (body && body->type == TOAD_NODE_BLOCK && body->data.block.has_var &&
        !eval_hoist_vars(body, local_env)) goto finish_call;
    if (generator) {
        /* A suspended generator owns this initialized call frame and the
         * retained definition. It never keeps a pointer to its caller. */
        result = toad_generator_create(local_env, func->data.script.body, definition, returns);
        if (result.type != TOAD_VAL_COROUTINE) goto finish_call;
        caller_env->curr_nodes = local_env->curr_nodes;
        caller_env->curr_loop_iterations = local_env->curr_loop_iterations;
        caller_env->curr_recursion--;
        if (frame_entered && caller_env->safe_point(caller_env->safe_point_user_data,
                TOAD_SAFE_POINT_FUNCTION_LEAVE, frame_bytes) != 0) caller_env->aborted = 1;
        return result;
    }
    if (!local_env->exec_script_body ||
        !local_env->exec_script_body(func, local_env, caller_env, &result)) {
        result = toad_env_eval_node(func->data.script.body, local_env);
    }
finish_call:
    if (snapshot) {
        toad_values_destroy(snapshot, argc);
        free(snapshot);
    }
    /* The evaluator returns the same value through FLOW_RETURN and the body
     * result. Select it before cloning, then release its single local owner. */
    local_result = local_env->flow == toad_FLOW_RETURN ? local_env->return_value : result;
    int async_body = func->data.script.body && func->data.script.body->type == TOAD_NODE_BLOCK &&
                     func->data.script.body->data.block.is_async_body;
    if (async_body && !local_env->aborted && local_env->flow == toad_FLOW_RETURN &&
        local_result.type == TOAD_VAL_ENUM &&
        vstr_eq(toad_enum_type_name(local_result), vstr_from_cstr(TOAD_ASYNC_HANDLE_TYPE))) {
        toad_value_t handle = local_result;
        local_env->flow = toad_FLOW_NORMAL;
        local_result = toad_call_internal("await", 1, &handle, local_env);
        toad_value_destroy(&handle);
    }
    if (returns && !local_env->aborted && (local_env->flow == toad_FLOW_RETURN ||
                                            local_env->flow == toad_FLOW_NORMAL)) {
        const toad_type_t *expected = returns;
        if (async_body) expected = returns->children;
        if (expected && expected->name && strcmp(expected->name,"void") == 0) {
            toad_value_destroy(&local_result);
            local_result = (toad_value_t){.type = TOAD_VAL_NULL};
            if (toad_is_assertion(expected) &&
                (!assertion_bound || (expected->children
                    ? !toad_type_accepts(expected->children, asserted, local_env)
                    : !eval_value_truthy(asserted)))) {
                throw_error(local_env, func->data.script.body,
                            "Assertion failed for parameter '%s'", expected->result->key);
            }
        } else {
            check_return_contract(expected, local_result, local_env, func->data.script.body,
                                  "Return value", predicate_matches);
        }
    }
    if (assertion_bound) toad_value_destroy(&asserted);
    result = zero;
    caller_env->curr_nodes = local_env->curr_nodes;
    caller_env->curr_loop_iterations = local_env->curr_loop_iterations;
    caller_env->aborted |= local_env->aborted;
    caller_env->curr_recursion--;

    if (local_env->aborted && local_env->error_msg[0]) {
        snprintf(caller_env->error_msg, sizeof(caller_env->error_msg), "%s", local_env->error_msg);
        caller_env->error_line = local_env->error_line;
        caller_env->error_column = local_env->error_column;
    }
    if (local_env->flow == toad_FLOW_THROW) {
        caller_env->flow = toad_FLOW_THROW;
        caller_env->error_value = toad_value_clone_to_env(local_env->error_value, caller_env);
        snprintf(caller_env->error_msg, sizeof(caller_env->error_msg), "%s",
                 local_env->error_msg);
        caller_env->error_line = local_env->error_line;
        caller_env->error_column = local_env->error_column;
        toad_value_destroy(&local_env->error_value);
    } else if (!caller_env->aborted) {
        if (inline_scalar(local_result.type)) {
            result = local_result;
        } else if (!local_env->arena.total_allocated && !local_env->arena.oversize_head &&
                   !local_env->arena.recycle_head &&
                   toad_value_is_movable_container(&local_result)) {
            result = local_result;
            local_result = (toad_value_t){.type = TOAD_VAL_NULL};
            if (returns && !caller_env->aborted &&
                !toad_materialize_elements(async_body ? returns->children : returns, &result, caller_env))
                toad_value_destroy(&result);
        } else {
            result = toad_value_clone_to_env(local_result, caller_env);
            if (returns && !caller_env->aborted &&
                !toad_materialize_elements(async_body ? returns->children : returns,&result,caller_env))
                toad_value_destroy(&result);
        }
        if (local_env->flow == toad_FLOW_YIELD) caller_env->flow = toad_FLOW_YIELD;
    }
    if (!inline_scalar(local_result.type)) toad_value_destroy(&local_result);
    release_frame_env(caller_env, frame);
    if (retained_definition) toad_env_release(definition);
    if (frame_entered &&
        caller_env->safe_point(caller_env->safe_point_user_data,
                               TOAD_SAFE_POINT_FUNCTION_LEAVE, frame_bytes) != 0)
        caller_env->aborted = 1;
    return result;
}

int toad_grow_value_array(toad_value_t **vals, size_t *cap, size_t needed) {
    if (!vals || !cap) return 0;
    if (needed <= *cap) return 1;

    size_t new_cap = (*cap > 0) ? *cap : 4;
    while (new_cap < needed) {
        if (new_cap > SIZE_MAX / 2u) {
            new_cap = needed;
            break;
        }
        new_cap *= 2;
    }
    if (new_cap < needed || new_cap > SIZE_MAX / sizeof(toad_value_t)) return 0;

    toad_value_t *new_vals = (toad_value_t*)realloc(*vals, new_cap * sizeof(toad_value_t));
    if (!new_vals) return 0;

    *vals = new_vals;
    *cap = new_cap;
    return 1;
}

int eval_may_rebind(const toad_node_t *node) {
    if (!node) return 0;
    switch (node->type) {
        case TOAD_NODE_NUMBER:
        case TOAD_NODE_INTEGER:
        case TOAD_NODE_STRING:
        case TOAD_NODE_NULL:
        case TOAD_NODE_VARIABLE:
            return 0;
        case TOAD_NODE_TYPE_ASSERTION:
            return eval_may_rebind(node->data.type_assertion.expression);
        case TOAD_NODE_BINARY_OP:
            return eval_may_rebind(node->data.binary.left) ||
                   eval_may_rebind(node->data.binary.right);
        default:
            return 1;
    }
}

/* One past the last argument that could modify an earlier value's binding. */
size_t eval_last_rebinding_arg(toad_node_t *const *nodes, size_t count) {
    while (count && !eval_may_rebind(nodes[count - 1])) --count;
    return count;
}

int eval_preserve_borrowed(toad_value_t *value, toad_env_t *env) {
    if (value->ownership != TOAD_VALUE_BORROWED) return 1;
    if (value->type == TOAD_VAL_COROUTINE || value->type == TOAD_VAL_FUNCTION ||
        toad_is_oop_value(value->type)) {
        *value = toad_value_retain(*value);
        return 1;
    }
    if (!value->storage && !toad_value_is_object_like(value) &&
        value->type != TOAD_VAL_LIST && value->type != TOAD_VAL_SET)
        return 1;

    /* A nested value's pool can disappear with its parent container. Copy
     * across pools, retaining managed storage when it already belongs here. */
    toad_value_t copy;
    if (toad_value_copy_to_env(*value, env, &copy) != 0) return 0;
    *value = copy;
    return 1;
}

/* Takes ownership of the source. The caller owns all *actual elements,
 * including a partial prefix if iteration or allocation fails. */
static int append_spread(toad_value_t source, const toad_node_t *node, toad_env_t *env,
                         toad_value_t **vals, size_t *actual, size_t *cap) {
    if (env && (env->flow != toad_FLOW_NORMAL || env->aborted)) goto failed;
    if (source.type == TOAD_VAL_COROUTINE) {
        toad_iterator_t iterator;
        int ok = eval_iterator_init(&iterator, source, 1, node, env);
        while (ok) {
            toad_value_t item;
            int rc = eval_iterator_next(&iterator, &item, env);
            if (rc <= 0) {
                toad_value_destroy(&item);
                ok = rc == 0;
                break;
            }
            if (!eval_loop_tick(env) || *actual == SIZE_MAX ||
                (*actual == *cap && !toad_grow_value_array(vals, cap, *actual + 1))) {
                toad_value_destroy(&item);
                ok = 0;
                break;
            }
            (*vals)[(*actual)++] = item;
        }
        eval_iterator_close(&iterator, env);
        return ok;
    }
    size_t length;
    switch (source.type) {
        case TOAD_VAL_VECTOR: length = source.data.vector.size; break;
        case TOAD_VAL_TYPED_ARRAY: length = source.data.typed_array.count; break;
        case TOAD_VAL_STRING: length = source.data.string.len; break;
        case TOAD_VAL_LIST:
        case TOAD_VAL_SET: length = source.data.list.count; break;
        default:
            throw_error(env, node, "Spread requires an iterable sequence");
            goto failed;
    }
    size_t needed;
    if (!toad_size_add(*actual, length, &needed) || !toad_grow_value_array(vals, cap, needed)) goto failed;
    for (size_t j = 0; j < length; ++j) {
        if (source.type == TOAD_VAL_VECTOR) {
            toad_value_t item = toad_val_num(source.data.vector.data[j]);
            if (node && node->type == TOAD_NODE_SPREAD && node->annotation)
                item = toad_restore_packed_integer(node->annotation, item, env);
            (*vals)[(*actual)++] = item;
        } else if (source.type == TOAD_VAL_TYPED_ARRAY) {
            (*vals)[(*actual)++] = toad_typed_array_get_value(source, j);
        } else {
            toad_value_t item;
            if (source.type == TOAD_VAL_STRING) {
                size_t start = j;
                while (j + 1 < length && ((unsigned char)source.data.string.data[j + 1] & 0xc0) == 0x80)
                    ++j;
                item = toad_val_str((vstr){.data = source.data.string.data + start,
                                           .len = j - start + 1});
            } else item = toad_value_borrow(source.data.list.items[j]);
            if (toad_value_copy_to_env(item, env, &(*vals)[*actual]) != 0) goto failed;
            ++*actual;
        }
    }
    toad_value_destroy(&source);
    return 1;
failed:
    toad_value_destroy(&source);
    return 0;
}

/* Spread is part of evaluating one operand. Preserve the expanded items
 * before a later operand can suspend or mutate the input collection. */
int eval_save_spread(toad_value_t *source, const toad_node_t *node, toad_env_t *env) {
    toad_value_t *items = NULL;
    size_t count = 0, capacity = 0;
    int ok = append_spread(*source, node, env, &items, &count, &capacity);
    /* The argument buffer uses realloc. Lists must use their vector allocator. */
    *source = toad_val_list_empty();
    for (size_t i = 0; ok && i < count; ++i)
        ok = toad_list_push(source, items[i]) == 0;
    toad_values_destroy(items, count);
    free(items);
    if (!ok && !env->aborted && env->flow == toad_FLOW_NORMAL)
        throw_error(env, node, "Cannot save spread arguments");
    return ok;
}

/* A non-spreading call with up to two arguments borrows storage from its
 * caller. Spread can change the count, so only heap storage is ever grown.
 * When borrow_fn_idx >= 0, a non-escaping arrow/function literal at that
 * argument position borrows the caller scope instead of cloning a closure. */
toad_value_t *eval_call_args_borrow(toad_node_t **nodes, size_t count, toad_env_t *env,
                                    size_t *out_count, toad_value_t *buffer, int borrow_fn_idx) {
    size_t actual = 0;
    size_t cap = count ? count : 1;
    toad_value_t *vals = NULL;
    *out_count = 0;
    if ((count && !nodes) || count > SIZE_MAX / sizeof(toad_value_t)) goto failed;
    int use_inline_args = buffer && count <= TOAD_INLINE_ARGS;
    for (size_t i = 0; use_inline_args && i < count; ++i)
        if (!nodes[i] || nodes[i]->type == TOAD_NODE_SPREAD) use_inline_args = 0;
    vals = use_inline_args ? buffer : malloc(cap * sizeof(*vals));
    if (!vals) goto failed;
    size_t last_rebind = count > 1 ? eval_last_rebinding_arg(nodes, count) : 0;
    for (size_t i = 0; i < count; ++i) {
        if (!nodes[i]) goto failed;
        if (nodes[i]->type == TOAD_NODE_SPREAD) {
            toad_value_t el = toad_env_eval_node(nodes[i]->data.spread.child, env);
            if (!append_spread(el, nodes[i], env, &vals, &actual, &cap)) goto failed;
        } else {
            if (actual == cap && (actual == SIZE_MAX || !toad_grow_value_array(&vals, &cap, actual + 1)))
                goto failed;
            if (borrow_fn_idx >= 0 && actual == (size_t)borrow_fn_idx &&
                nodes[i]->type == TOAD_NODE_FUNCTION_EXPRESSION &&
                nodes[i]->data.func_def.body &&
                !(nodes[i]->data.func_def.body->type == TOAD_NODE_BLOCK &&
                  (nodes[i]->data.func_def.body->data.block.is_generator ||
                   nodes[i]->data.func_def.body->data.block.is_async_body ||
                   nodes[i]->data.func_def.body->data.block.bind_receiver))) {
                if (env && !eval_node_tick(env)) goto failed;
                if (env && nodes[i]->line > 0) {
                    env->last_line = nodes[i]->line;
                    env->last_column = nodes[i]->column;
                }
                toad_value_t arg = {.type = TOAD_VAL_FUNCTION, .ownership = TOAD_VALUE_BORROWED};
                arg.data.function.arg_params = nodes[i]->data.func_def.arg_params;
                arg.data.function.body = nodes[i]->data.func_def.body;
                arg.data.function.closure_env = NULL;
                toad_func_set_meta(&arg, nodes[i]->data.func_def.arg_count, TOAD_ACCESS_PUBLIC, 0);
                vals[actual++] = arg;
                continue;
            }
            toad_value_t arg = toad_env_eval_node(nodes[i], env);
            if ((arg.type == TOAD_VAL_FUNCTION || arg.type == TOAD_VAL_COROUTINE) &&
                arg.ownership == TOAD_VALUE_BORROWED)
                arg = toad_value_retain(arg);
            vals[actual++] = arg;
            if (env && (env->flow != toad_FLOW_NORMAL || env->aborted)) goto failed;
            if (i + 1 < last_rebind && !eval_preserve_borrowed(&vals[actual - 1], env)) goto failed;
        }
    }
    *out_count = actual;
    return vals;

failed:
    toad_values_destroy(vals, actual);
    if (vals != buffer) free(vals);
    if (env && env->flow == toad_FLOW_NORMAL && !env->aborted) {
        env->aborted = 1;
        snprintf(env->error_msg, sizeof(env->error_msg), "failed to allocate call arguments");
    }
    return NULL;
}

toad_value_t *eval_call_args(toad_node_t **nodes, size_t count, toad_env_t *env,
                             size_t *out_count, toad_value_t *buffer) {
    return eval_call_args_borrow(nodes, count, env, out_count, buffer, -1);
}

toad_value_t *eval_expand_args(toad_node_t **nodes, size_t count, toad_env_t *env, size_t *out_count) {
    return eval_call_args(nodes, count, env, out_count, NULL);
}

/* Syntax, reflection metadata and instance data have the same lifetime as
 * their script owner. A retained value holds a small reference counted handle
 * in the root pool. This keeps the handle valid while cross-references are
 * dropped, even when an earlier object in a cycle was already destroyed. */
int toad_env_attach_object(toad_env_t *scope, toad_value_t object) {
    toad_value_t *slot = mem_alloc(&scope->arena, sizeof(*slot));
    if (!slot) return 0;
    mem_buffer_t *storage = mem_get_buffer(&scope->closure_root->arena, sizeof(scope));
    if (!storage) return 0;
    memcpy(mem_buffer_data(storage), &scope, sizeof(scope));
    mem_set_used(storage, sizeof(scope));
    toad_object_set_storage(object, storage);
    *slot = object;
    slot->storage = storage;
    ((toad_var_table_t *)scope->vars)->object = slot;
    return 1;
}

int toad_env_retain_class(toad_env_t *scope, toad_class_t *klass) {
    if (!scope || !scope->vars || !klass) return 0;
    toad_value_t *slot = mem_alloc(&scope->arena, sizeof(*slot));
    if (!slot) return 0;
    *slot = toad_value_retain(toad_val_class(klass));
    ((toad_var_table_t *)scope->vars)->owner_class = slot;
    return 1;
}

/* Lists are prepended within each class. Reverse the complete chain to
 * evaluate base fields first and preserve declaration order within a class.
 * Keep deep inheritance off the native call stack. */
/* Each admission may synchronously call an executor which creates other
 * Promises. A nested call must restore the outer caller's borrowed site. */
toad_value_t toad_call_promise(toad_env_t *env, const toad_node_t *site,
                                  const char *name, size_t argc, toad_value_t *args) {
    toad_var_table_t *vars = env->vars;
    if (!vars) return throw_error(env, site, "Promise: missing caller scope");
    const toad_node_t *saved = vars->promise_site;
    vars->promise_site = site;
    toad_value_t result = toad_call_internal(name, argc, args, env);
    vars->promise_site = saved;
    return result;
}

static int append_list(toad_value_t *list, const toad_value_t *args, size_t argc) {
    if (argc == 1) return toad_list_push(list, args[0]) == 0;
    toad_value_t batch = toad_val_list_empty();
    size_t old = list->data.list.count;
    for (size_t i = 0; i < argc; ++i) {
        if (toad_list_push(&batch, args[i]) != 0) {
            toad_value_destroy(&batch);
            return 0;
        }
    }
    for (size_t i = 0; i < argc; ++i) {
        if (toad_list_push(list, batch.data.list.items[i]) != 0) {
            while (list->data.list.count > old)
                toad_value_destroy(&list->data.list.items[--list->data.list.count]);
            toad_value_destroy(&batch);
            return 0;
        }
    }
    toad_value_destroy(&batch);
    return 1;
}

toad_value_t toad_env_array_mutate(mc_ctx_t *mc, int push) {
    toad_env_t *env = mc->env;
    const toad_node_t *target = mc->obj_node;
    if (!target || target->type != TOAD_NODE_VARIABLE || (!push && mc->argc))
        return throw_error(env, target, "Expected a writable array and valid arguments");
    const char *name = target->data.variable.name;
    toad_env_t *owner = NULL;
    toad_var_entry_t *entry = toad_env_find_binding(env, name, &owner);
    if (entry && entry->cell) owner = entry->cell->owner;
    toad_var_entry_t *slot = binding_slot(entry);
    if (!slot || (slot->value.type != TOAD_VAL_LIST && slot->value.type != TOAD_VAL_VECTOR))
        return throw_error(env, target, "Array binding '%s' changed during call", name);
    if (slot->is_constant || toad_ambient_read(target))
        return throw_error(env, target, "Cannot reassign constant '%s'", name);
    int vector = slot->value.type == TOAD_VAL_VECTOR;
    size_t count = vector ? slot->value.data.vector.size : slot->value.data.list.count;
    if (slot->contract && !toad_check_resize(env, target, name, slot->contract,
                                              slot->value, mc->args, mc->argc, push))
        return toad_val_num(0);
    if (push && !mc->argc) return toad_val_num((double)count);
    if (!push && !count) return (toad_value_t){.type = TOAD_VAL_NULL};
    size_t length;
    if (!toad_size_add(count, mc->argc, &length) || slot->revision == UINT64_MAX)
        return throw_error(env, target, "Array size or revision overflow");
    toad_value_t *array = toad_env_edit_collection(env, name, slot->revision);
    if (!array) return throw_error(env, target, "Cannot edit array '%s'", name);
    toad_value_t result;
    if (push) {
        int ok = vector ? toad_vector_extend(array, mc->args, mc->argc, &owner->arena, 1)
                        : append_list(array, mc->args, mc->argc);
        if (!ok) return throw_error(env, target, "Failed to append array elements");
        result = toad_val_num((double)length);
    } else if (vector) {
        result = toad_val_num(array->data.vector.data[--array->data.vector.size]);
        mem_set_used(array->storage, array->data.vector.size * sizeof(double));
    } else {
        toad_value_t *last = &array->data.list.items[count - 1];
        if (toad_value_copy_to_env(toad_value_borrow(*last), env, &result) != 0) return toad_val_num(0);
        toad_value_destroy(last);
        --array->data.list.count;
    }
    ++slot->revision;
    return result;
}

/* The argument may run arbitrary code. Only a still-selected mutable
 * binding can be edited, and a record cannot lose a required field. */
toad_value_t toad_env_delete_map_entry(mc_ctx_t *mc, const char *key) {
    toad_env_t *env = mc->env;
    const toad_node_t *site = mc->obj_node;
    if (!site || (site->type != TOAD_NODE_VARIABLE && site->type != TOAD_NODE_THIS))
        return throw_error(env, site, "delete requires a writable object binding");
    const char *name = site->type == TOAD_NODE_THIS ? "this" : site->data.variable.name;
    toad_var_entry_t *slot = binding_slot(toad_env_find_binding(env, name, NULL));
    if (!slot || slot->uninitialized || !toad_value_is_object_like(&slot->value) ||
        (mc->receiver_revision && slot->revision != mc->receiver_revision))
        return throw_error(env, site, "Object binding '%s' changed during delete", name);
    if (slot->is_constant || toad_ambient_read(site))
        return throw_error(env, site, "Cannot delete a field of constant '%s'", name);
    const toad_type_t *field = slot->contract;
    if (field && !toad_project_element(env, site, name, &field, slot->value, key, 0, 1))
        return toad_val_num(0);
    if (field && !field->optional)
        return throw_error(env, site, "Cannot delete required field '%s'", key);
    if (!toad_map_has(&slot->value, key)) return toad_val_num(0);
    if (slot->revision == UINT64_MAX)
        return throw_error(env, site, "Binding revision overflow");
    toad_value_t *value = toad_env_edit_collection(env, name, slot->revision);
    if (!value || !toad_map_delete(value, key))
        return throw_error(env, site, "Failed to delete field '%s'", key);
    ++slot->revision;
    return toad_val_num(1);
}

/* The Promise may settle after both the caller and its compiled plan
 * have gone away. Copy only the call location and concrete types. */
int toad_capture_promise_site(toad_env_t *caller, toad_env_t *task, toad_node_t **out) {
    const toad_var_table_t *vars = caller->vars;
    const toad_node_t *site = vars ? vars->promise_site : NULL;
    *out = NULL;
    if (!site || !site->type_args) return 1;
    toad_node_t *copy = mem_alloc(&task->arena, sizeof(*copy));
    if (!copy) return 0;
    *copy = (toad_node_t){.type = TOAD_NODE_FUNCTION_CALL, .line = site->line,
                          .column = site->column, .arena = &task->arena};
    copy->type_args = toad_copy_type_arguments(site->type_args, caller, &task->arena);
    if (!copy->type_args) return 0;
    *out = copy;
    return 1;
}

int toad_env_last_line(const toad_env_t *env) {
    return env ? env->last_line : 0;
}

int toad_env_last_column(const toad_env_t *env) {
    return env ? env->last_column : 0;
}


/* =========================================================================
 * Closure free-variable collection (capture-by-need snapshots)
 * ========================================================================= */

typedef struct {
    char **names;
    size_t count;
    size_t capacity;
    mem_pool_t *arena;
    int receiver_only;
    int receiver;
    int failed;
} toad_free_var_collector_t;

static int collect_name(toad_free_var_collector_t *c, const char *name) {
    char **new_names;
    size_t i;
    if (!c || !name || !*name) return 1;
    for (i = 0; i < c->count; ++i) {
        if (strcmp(c->names[i], name) == 0) return 1;
    }
    if (c->count == c->capacity) {
        size_t new_cap = c->capacity ? c->capacity * 2 : 16;
        size_t bytes;
        if ((c->capacity && new_cap < c->capacity) ||
            !toad_size_mul(new_cap, sizeof(char *), &bytes)) return 0;
        new_names = (char **)mem_alloc(c->arena, bytes);
        if (!new_names) return 0;
        if (c->names) memcpy(new_names, c->names, c->count * sizeof(char *));
        c->names = new_names;
        c->capacity = new_cap;
    }
    if (c->count == SIZE_MAX) return 0;
    size_t name_len = strlen(name);
    size_t name_bytes;
    if (!toad_size_add(name_len, 1, &name_bytes)) return 0;
    c->names[c->count] = (char *)mem_alloc(c->arena, name_bytes);
    if (!c->names[c->count]) return 0;
    memcpy(c->names[c->count], name, name_bytes);
    c->count++;
    return 1;
}

static void toad_collector_add(toad_free_var_collector_t *c, const char *name) {
    if (c->receiver_only) {
        if (name && !strcmp(name, "this")) c->receiver = 1;
    } else if (!c->failed && !collect_name(c, name)) c->failed = 1;
}

static void toad_collect_free_vars_node(const toad_node_t *node,
                                        toad_free_var_collector_t *c);

int toad_initializer_uses_receiver(const toad_node_t *node) {
    toad_free_var_collector_t collector = {.receiver_only = 1};
    toad_collect_free_vars_node(node, &collector);
    return collector.receiver;
}

static void toad_collect_default_refs(toad_node_t *const *params, size_t count,
                                     toad_free_var_collector_t *c) {
    for (size_t i = 0; i < count; ++i) {
        toad_node_t *binding = params[i];
        if (!binding) continue;
        if (binding->type == TOAD_NODE_DESTRUCTURING_ASSIGNMENT) {
            toad_collect_free_vars_node(binding->data.destructuring.value, c);
            binding = binding->data.destructuring.targets;
        }
        if (binding->type == TOAD_NODE_ASSIGNMENT)
            toad_collect_free_vars_node(binding->data.assignment.value, c);
        else if (binding->type == TOAD_NODE_VECTOR)
            toad_collect_default_refs(binding->data.vector.elements, binding->data.vector.count, c);
        else if (binding->type == TOAD_NODE_MAP_LITERAL)
            toad_collect_default_refs(binding->data.map_literal.values,
                                      binding->data.map_literal.count, c);
    }
}

static void toad_collect_free_vars_node(const toad_node_t *node,
                                          toad_free_var_collector_t *c) {
    size_t i;
    if (!node || c->failed || c->receiver) return;
    switch (node->type) {
        case TOAD_NODE_VARIABLE:
            toad_collector_add(c, node->data.variable.name);
            break;
        case TOAD_NODE_BINARY_OP:
            toad_collect_free_vars_node(node->data.binary.left, c);
            toad_collect_free_vars_node(node->data.binary.right, c);
            break;
        case TOAD_NODE_INVOKE:
        case TOAD_NODE_FUNCTION_CALL:
            toad_collect_free_vars_node(node->data.function.callee, c);
            /* The callee name is a free-variable reference (e.g. a(1)). */
            toad_collector_add(c, node->data.function.name);
            for (i = 0; i < node->data.function.arg_count; ++i)
                toad_collect_free_vars_node(node->data.function.args[i], c);
            break;
        case TOAD_NODE_ASSIGNMENT:
            toad_collector_add(c, node->data.assignment.name);
            toad_collect_free_vars_node(node->data.assignment.value, c);
            break;
        case TOAD_NODE_IF:
            toad_collect_free_vars_node(node->data.if_stmt.condition, c);
            toad_collect_free_vars_node(node->data.if_stmt.if_branch, c);
            toad_collect_free_vars_node(node->data.if_stmt.else_branch, c);
            break;
        case TOAD_NODE_WHILE:
            toad_collect_free_vars_node(node->data.while_loop.condition, c);
            toad_collect_free_vars_node(node->data.while_loop.body, c);
            break;
        case TOAD_NODE_FOR:
            toad_collect_free_vars_node(node->data.for_loop.init, c);
            toad_collect_free_vars_node(node->data.for_loop.condition, c);
            toad_collect_free_vars_node(node->data.for_loop.post, c);
            toad_collect_free_vars_node(node->data.for_loop.body, c);
            break;
        case TOAD_NODE_BLOCK:
            for (i = 0; i < node->data.block.count; ++i)
                toad_collect_free_vars_node(node->data.block.statements[i], c);
            break;
        case TOAD_NODE_FLOW:
            toad_collect_free_vars_node(node->data.flow.value, c);
            break;
        case TOAD_NODE_VECTOR:
            for (i = 0; i < node->data.vector.count; ++i)
                toad_collect_free_vars_node(node->data.vector.elements[i], c);
            break;
        case TOAD_NODE_INDEX_SET:
        case TOAD_NODE_INDEX:
            toad_collect_free_vars_node(node->data.index_access.value, c);
            toad_collect_free_vars_node(node->data.index_access.array, c);
            toad_collect_free_vars_node(node->data.index_access.index, c);
            break;
        case TOAD_NODE_SLICE:
            toad_collect_free_vars_node(node->data.slice.array, c);
            toad_collect_free_vars_node(node->data.slice.start, c);
            toad_collect_free_vars_node(node->data.slice.end, c);
            break;
        case TOAD_NODE_FUNCTION_DEFINITION:
        case TOAD_NODE_FUNCTION_EXPRESSION:
            /* Nested functions can refer to outer bindings in their defaults
             * even when neither function's body mentions those bindings. */
            toad_collect_free_vars_node(node->data.func_def.body, c);
            toad_collect_default_refs(node->data.func_def.arg_params,
                                      node->data.func_def.arg_count, c);
            break;
        case TOAD_NODE_GENERATOR_FUNCTION:
            toad_collect_free_vars_node(node->data.generator_def.body, c);
            toad_collect_default_refs(node->data.generator_def.arg_params,
                                      node->data.generator_def.arg_count, c);
            break;
        case TOAD_NODE_MEMBER_CALL:
            toad_collect_free_vars_node(node->data.member_call.object, c);
            for (i = 0; i < node->data.member_call.arg_count; ++i)
                toad_collect_free_vars_node(node->data.member_call.args[i], c);
            break;
        case TOAD_NODE_CONSTANT_DECL:
            toad_collect_free_vars_node(node->data.assignment.value, c);
            break;
        case TOAD_NODE_SWITCH:
            toad_collect_free_vars_node(node->data.switch_stmt.value, c);
            for (i = 0; i < node->data.switch_stmt.case_count; ++i) {
                toad_collect_free_vars_node(node->data.switch_stmt.cases[i * 2], c);
                toad_collect_free_vars_node(node->data.switch_stmt.cases[i * 2 + 1], c);
            }
            toad_collect_free_vars_node(node->data.switch_stmt.default_case, c);
            break;
        case TOAD_NODE_DO_WHILE:
            toad_collect_free_vars_node(node->data.do_while.body, c);
            toad_collect_free_vars_node(node->data.do_while.condition, c);
            break;
        case TOAD_NODE_MAP_LITERAL:
            for (i = 0; i < node->data.map_literal.count; ++i)
                toad_collect_free_vars_node(node->data.map_literal.values[i], c);
            break;
        case TOAD_NODE_MEMBER_ACCESS:
            toad_collect_free_vars_node(node->data.member_access.object, c);
            break;
        case TOAD_NODE_MEMBER_SET:
            toad_collect_free_vars_node(node->data.member_set.object, c);
            toad_collect_free_vars_node(node->data.member_set.value, c);
            break;
        case TOAD_NODE_FOR_IN:
            toad_collect_free_vars_node(node->data.for_in.collection, c);
            toad_collect_free_vars_node(node->data.for_in.body, c);
            break;
        case TOAD_NODE_DESTRUCTURING_ASSIGNMENT:
            toad_collect_free_vars_node(node->data.destructuring.targets, c);
            toad_collect_free_vars_node(node->data.destructuring.value, c);
            break;
        case TOAD_NODE_TRY_CATCH:
            toad_collect_free_vars_node(node->data.try_catch.try_body, c);
            toad_collect_free_vars_node(node->data.try_catch.catch_body, c);
            toad_collect_free_vars_node(node->data.try_catch.finally_body, c);
            break;
        case TOAD_NODE_THROW:
            toad_collect_free_vars_node(node->data.throw_stmt.value, c);
            break;
        case TOAD_NODE_YIELD:
            toad_collect_free_vars_node(node->data.yield_expr.value, c);
            break;
        case TOAD_NODE_CLASS_DEF:
            toad_collect_free_vars_node(node->data.class_def.constructor, c);
            for (i = 0; i < node->data.class_def.method_count; ++i)
                toad_collect_free_vars_node(node->data.class_def.methods[i], c);
            for (i = 0; i < node->data.class_def.static_method_count; ++i)
                toad_collect_free_vars_node(node->data.class_def.static_methods[i], c);
            break;
        case TOAD_NODE_METHOD:
            toad_collect_default_refs(node->data.method.arg_params, node->data.method.arg_count, c);
            toad_collect_free_vars_node(node->data.method.body, c);
            break;
        case TOAD_NODE_FIELD_DECL:
            toad_collect_free_vars_node(node->data.field_decl.initializer, c);
            break;
        case TOAD_NODE_THIS:
            toad_collector_add(c, "this");
            break;
        case TOAD_NODE_NEW:
            toad_collector_add(c, node->data.new_expr.class_name);
            for (i = 0; i < node->data.new_expr.arg_count; ++i)
                toad_collect_free_vars_node(node->data.new_expr.args[i], c);
            break;
        case TOAD_NODE_SUPER:
            toad_collector_add(c, "this");
            for (i = 0; i < node->data.super_expr.arg_count; ++i)
                toad_collect_free_vars_node(node->data.super_expr.args[i], c);
            break;
        case TOAD_NODE_INSTANCEOF:
            toad_collect_free_vars_node(node->data.instanceof_expr.object, c);
            toad_collect_free_vars_node(node->data.instanceof_expr.class_expr, c);
            break;
        case TOAD_NODE_TYPE_ASSERTION:
            toad_collect_free_vars_node(node->data.type_assertion.expression, c);
            break;
        case TOAD_NODE_SPREAD:
            toad_collect_free_vars_node(node->data.spread.child, c);
            break;
        case TOAD_NODE_TEMPLATE_STRING:
            for (size_t i = 0; i < node->data.template_string.part_count; ++i) {
                toad_collect_free_vars_node(node->data.template_string.parts[i], c);
            }
            break;
        default:
            break;
    }
}

char **toad_collect_closure_free_vars(const toad_node_t *body,
                                        toad_node_t *const *arg_params,
                                        size_t arg_count,
                                        mem_pool_t *arena) {
    toad_free_var_collector_t c;
    char **result;
    size_t i, j, out = 0;
    if (!arena || !body || (arg_count && !arg_params)) return NULL;
    memset(&c, 0, sizeof(c));
    c.arena = arena;
    toad_collect_free_vars_node(body, &c);
    if (c.failed) return NULL;
    for (i = 0; i < c.count; ++i) {
        int is_param = 0;
        for (j = 0; j < arg_count; ++j) {
            toad_node_t *binding = arg_params[j];
            const char *name = NULL;
            if (binding && binding->type == TOAD_NODE_VARIABLE)
                name = binding->data.variable.name;
            else if (binding && binding->type == TOAD_NODE_ASSIGNMENT)
                name = binding->data.assignment.name;
            if (name && strcmp(c.names[i], name) == 0) {
                is_param = 1;
                break;
            }
        }
        if (!is_param) c.names[out++] = c.names[i];
    }
    c.count = out;
    /* Defaults run before their parameter is bound and can reference captures
     * that the body never mentions. Earlier parameters shadow these captures. */
    toad_collect_default_refs(arg_params, arg_count, &c);
    if (c.failed) return NULL;
    size_t result_count;
    size_t result_bytes;
    if (!toad_size_add(c.count, 1, &result_count) ||
        !toad_size_mul(result_count, sizeof(char *), &result_bytes)) return NULL;
    result = (char **)mem_alloc(arena, result_bytes);
    if (!result) return NULL;
    if (c.count) memcpy(result, c.names, c.count * sizeof(*result));
    result[c.count] = NULL;
    return result;
}
