/**
 * @file runtime.c
 * @brief runtime environment, value ownership, and symbol table support
 */

#include <toad/engine.h>
#include <toad/detail/grammar_gen.h>
#include "internal.h"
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

static void toad_closure_chain_acquire(void) {
    while (atomic_flag_test_and_set_explicit(&toad_closure_chain_lock,
                                             memory_order_acquire)) {
    }
}

static void toad_closure_chain_release(void) {
    atomic_flag_clear_explicit(&toad_closure_chain_lock, memory_order_release);
}

#ifdef _WIN32
#include <windows.h>
static uintptr_t toad_current_tid(void) { return (uintptr_t)GetCurrentThreadId(); }
#else
#include <pthread.h>
static uintptr_t toad_current_tid(void) { return (uintptr_t)pthread_self(); }
#endif

/* Only captured bindings need a stable address. Entries in the open-addressed
 * table may move. A cell is shared by the declaring scope and its closures,
 * and its managed payload lives in the execution root's arena. */
typedef struct toad_cell_s toad_cell_t;
typedef struct {
    char *name;
    toad_value_t value;
    int is_constant;
    int is_borrowed;
    toad_cell_t *cell;
    unsigned char uninitialized;
    unsigned char lexical;
    const toad_type_t *contract;
    mem_pool_t *contract_pool; /* NULL for parameters borrowed from an active definition. */
    uint64_t revision;
} toad_var_entry_t;

struct toad_cell_s {
    size_t refs;
    size_t trial_refs;
    toad_env_t *owner;
    toad_var_entry_t binding;
};

static void release_contract(toad_var_entry_t *entry) {
    if (entry->contract_pool) {
        mem_destroy(entry->contract_pool);
        free(entry->contract_pool);
        entry->contract_pool = NULL;
    }
    entry->contract = NULL;
}

static toad_var_entry_t *binding_slot(toad_var_entry_t *entry) {
    return entry && entry->cell ? &entry->cell->binding : entry;
}

static const toad_var_entry_t *binding_slot_const(const toad_var_entry_t *entry) {
    return entry && entry->cell ? &entry->cell->binding : entry;
}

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

enum { TOAD_FRAME_SLOTS = 4, TOAD_FRAME_NAME_BYTES = 24 };
typedef struct {
    toad_var_entry_t entry;
    char name[TOAD_FRAME_NAME_BYTES];
} toad_frame_slot_t;

typedef struct {
    hash_map_t map;
    int block_scope;
    int module_scope;
    unsigned char marked;
    unsigned char sweeping;
    unsigned char captured; /* Sticky once any local has been promoted to a cell. */
    atomic_int has_writes; /* Keep scope flags together in every call frame. */
    uint64_t serial; /* Root allocation counter or position in its chain. */
    size_t trial_refs;
    toad_env_t *pending;
    toad_value_t *object;
    toad_coroutine_t *generator;
    toad_write_path_t *writes; /* Non-owning, only on the capture root. */
    const toad_type_t *type_arguments;
    const toad_node_t *promise_site; /* Borrowed only during synchronous task admission. */
    toad_frame_slot_t *slots;
    size_t count;
} toad_var_table_t;

typedef struct {
    toad_env_t env;
    toad_var_table_t vars;
    toad_frame_slot_t slots[TOAD_FRAME_SLOTS];
} toad_call_frame_t;

const toad_type_t *toad_env_type_arguments(const toad_env_t *env) {
    for (; env; env = env->parent) {
        const toad_var_table_t *vars = env->vars;
        if (vars && vars->type_arguments) return vars->type_arguments;
    }
    return NULL;
}

static int init_var_table(toad_var_table_t *vars, toad_frame_slot_t *slots) {
    memset(vars, 0, sizeof(*vars));
    vars->slots = slots;
    atomic_init(&vars->has_writes, 0);
    return hash_map_init_bytes(&vars->map, sizeof(char *), _Alignof(char *),
                               sizeof(toad_var_entry_t), _Alignof(toad_var_entry_t),
                               SIZE_MAX, toad_var_name_hash, toad_var_name_equal, NULL) == STL_OK;
}

static toad_var_table_t *toad_var_table_new(void) {
    toad_var_table_t *vars = calloc(1, sizeof(*vars));
    if (!vars) return NULL;
    if (!init_var_table(vars, NULL)) {
        free(vars);
        return NULL;
    }
    return vars;
}

static toad_var_entry_t *var_local(toad_var_table_t *vars, const char *name) {
    for (size_t i = 0; i < vars->count; ++i)
        if (strcmp(vars->slots[i].name, name) == 0) return &vars->slots[i].entry;
    return hash_map_get(&vars->map, &name);
}

static size_t var_capacity(const toad_var_table_t *vars) {
    return vars->count + hash_map_capacity(&vars->map);
}

static const toad_var_entry_t *var_at(const toad_var_table_t *vars, size_t index) {
    if (index < vars->count) return &vars->slots[index].entry;
    return hash_map_value_at_const(&vars->map, index - vars->count);
}

/* Short-lived scalar frames normally never spill. Once the inline entries
 * fill, use the same CSTL hash implementation as the environment. Linear
 * deduplication across a large collection made every quota check quadratic. */
enum { TOAD_INLINE_IDENTITIES = 4, TOAD_MEASURE_BATCH_DEPTH = 32 };
typedef struct {
    void *first[TOAD_INLINE_IDENTITIES];
    hash_set_t *more;
    unsigned count;
    int failed;
} toad_ptr_set_t;

typedef struct {
    toad_ptr_set_t lists, maps, classes, instances;
    mem_pool_t *owner_arena;
} toad_release_state_t;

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

static void toad_release_state_destroy(toad_release_state_t *state) {
    ptr_set_destroy(&state->lists);
    ptr_set_destroy(&state->maps);
    ptr_set_destroy(&state->classes);
    ptr_set_destroy(&state->instances);
}

static void toad_release_value(toad_value_t *value, toad_release_state_t *state);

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

    if (value.ownership == TOAD_VALUE_OWNED &&
        (value.storage || value.storage_aux) &&
        (!value.storage || mem_buffer_pool(value.storage) == &dst_env->arena) &&
        (!value.storage_aux || mem_buffer_pool(value.storage_aux) == &dst_env->arena))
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

/* These values have no referenced storage, regardless of the binding's
 * arena. Their entire representation can be copied on a read or write. */
static inline int inline_scalar(toad_value_type_t type) {
    return type == TOAD_VAL_INTEGER || type == TOAD_VAL_NUMBER ||
           type == TOAD_VAL_BOOL || type == TOAD_VAL_NULL;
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

typedef enum {
    TOAD_BIND_STORE,
    TOAD_BIND_CLONE,
    TOAD_BIND_BORROW
} toad_binding_mode_t;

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
        toad_var_entry_t added = { .name = strdup(name), .value.type = TOAD_VAL_NULL };
        if (!added.name || hash_map_put(&vars->map, &added.name, &added) != STL_OK) {
            free(added.name);
            goto allocation_failed;
        }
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
        if (mode == TOAD_BIND_CLONE) stored = toad_value_clone_to_env(value, owner);
        if (!owner->aborted && entry->contract && mode == TOAD_BIND_STORE &&
            !toad_materialize_elements(entry->contract, &stored, owner)) {
            if (!value.storage || value.ownership != TOAD_VALUE_OWNED || value.storage != stored.storage)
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
            if (hash_map_remove(&vars->map, &name, &removed) == STL_OK)
                free(removed.name);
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

static int toad_env_bind_local(toad_env_t *env, const char *name, toad_value_t value,
                               int is_constant, toad_binding_mode_t mode) {
    toad_var_entry_t *entry = env && env->vars && name ? var_local(env->vars, name) : NULL;
    return bind_entry(env, name, value, is_constant, mode, entry);
}

void toad_env_set_local(toad_env_t *env, const char *name, toad_value_t value) {
    (void)toad_env_bind_local(env, name, value, 0, TOAD_BIND_STORE);
}

int toad_env_bind_constant(toad_env_t *env, const char *name, toad_value_t value) {
    return toad_env_bind_local(env, name, value, 1, TOAD_BIND_STORE);
}

void toad_env_set_local_borrowed(toad_env_t *env, const char *name, toad_value_t value) {
    (void)toad_env_bind_local(env, name, value, 0, TOAD_BIND_BORROW);
}

/* The returned slot is borrowed only until the next table mutation. */
static toad_var_entry_t *toad_env_find_binding(toad_env_t *env, const char *name,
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

void toad_env_set(toad_env_t *env, const char *name, toad_value_t value) {
    (void)toad_env_assign(env, name, value);
}

typedef struct {
    const char *name;
    toad_value_t value;
} pattern_write_t;

typedef struct {
    toad_env_t *env;
    toad_env_t *owner;
    int constant;
    int assign;
    pattern_write_t *writes;
    size_t count, capacity;
    toad_pattern_cursor_t *cursor;
} pattern_state_t;

typedef struct {
    toad_iterator_t iterator;
    toad_value_t item;
    int present;
} pattern_stream_t;

typedef struct {
    size_t index;
    const toad_type_t *element;
    pattern_stream_t *stream;
} pattern_position_t;

struct toad_pattern_cursor_s {
    pattern_state_t state;
    toad_value_t rhs;
    const toad_node_t *missing;
    const toad_value_t *input;
    pattern_position_t *path;
    size_t capacity;
};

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
    toad_var_entry_t *slot = binding_slot(toad_env_find_binding(env, name, NULL));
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

// Symbol Table Implementation
static void toad_env_init_storage(toad_env_t *env, toad_call_frame_t *frame) {
    if (env) {
        memset(env, 0, sizeof(toad_env_t));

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

void toad_env_init_child(toad_env_t *env, toad_env_t *parent) {
    init_child(env, parent, NULL);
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

static toad_env_t *capture_root(toad_env_t *env) {
    while (env->parent) env = env->parent;
    return env->closure_root ? env->closure_root : env;
}

/* Nested writes copy a changed container back into its binding. Direct
 * writes can replace its first child in place without changing the binding.
 * Watch only that selected slot, for the lifetime of the selection. No
 * borrowed value or table entry is kept across user code. The root already
 * serializes its callback and generator links with the closure-chain lock. */
void toad_watch_collection(toad_env_t *env, toad_write_path_t *path) {
    toad_var_table_t *owner = capture_root(env)->vars;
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
    toad_var_table_t *owner = capture_root(env)->vars;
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
    if (link_snapshot(capture_root(frame), frame)) return 1;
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
    toad_env_t *root = capture_root(env);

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
        cell->owner = scope->closure_root ? scope->closure_root : capture_root(source);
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
    if (!alias.name || hash_map_put(scope->vars, &alias.name, &alias) != STL_OK) {
        free(alias.name);
        return 0;
    }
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
        if (!name || hash_map_contains(scope->vars, &name)) continue;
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

static toad_env_t *new_capture_scope(toad_env_t *env) {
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
    toad_env_t *scope = new_capture_scope(env);
    return scope && capture_names(scope, env, node) ? scope : NULL;
}

/* All functions declared in the same block share one owned syntax arena
 * and one set of captures. Sibling references never own that arena. */
int toad_bind_local_functions(toad_env_t *env, const toad_node_t *block) {
    toad_env_t *scope = new_capture_scope(env);
    if (!scope) goto fail;
    for (size_t i = 0; i < block->data.block.count; ++i) {
        const toad_node_t *stmt = block->data.block.statements[i];
        if (!eval_named_declaration(stmt)) continue;
        const char *name = stmt->data.func_def.name;
        toad_node_t *fn = toad_node_copy(stmt, &scope->arena);
        if (!fn || !fn->data.func_def.body) goto fail;
        toad_value_t value = {.type = TOAD_VAL_FUNCTION, .ownership = TOAD_VALUE_BORROWED};
        value.data.function.arg_params = fn->data.func_def.arg_params;
        value.data.function.arg_count = fn->data.func_def.arg_count;
        value.data.function.body = fn->data.func_def.body;
        value.data.function.closure_env = scope;
        value.data.function.access_level = TOAD_ACCESS_PUBLIC;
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
    toad_env_t *root = capture_root(env);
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

static int grow_value_array(toad_value_t **vals, size_t *cap, size_t needed);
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
            !grow_value_array(&seen->pending, &seen->capacity, seen->count + 1))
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
                if (value->data.list.capacity > SIZE_MAX / sizeof(toad_value_t))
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
    total = toad_add_bytes_sat(total, toad_table_storage_bytes(&vars->map));
    if (vars->object) {
        field_bytes_t fields = {seen, toad_object_storage_bytes(*vars->object), depth};
        visit_object_fields(*vars->object, count_field_bytes, &fields);
        total = toad_add_bytes_sat(total, fields.bytes);
    }
    for (size_t slot = 0; slot < var_capacity(vars); ++slot) {
        const toad_var_entry_t *entry =
            var_at(vars, slot);
        if (!entry) continue;
        if (slot >= vars->count && entry->name)
            total = toad_add_bytes_sat(total, strlen(entry->name) + 1);
        if (entry->cell) {
            if (!ptr_set_mark_seen(&seen->cells, entry->cell)) continue;
            total = toad_add_bytes_sat(total, sizeof(toad_cell_t));
            entry = binding_slot_const(entry);
            if (entry->value.storage && mem_buffer_pool(entry->value.storage) != &env->arena &&
                mem_buffer_pool(entry->value.storage) != seen->owner_arena)
                total = toad_add_bytes_sat(total, mem_buffer_used(entry->value.storage));
            if (entry->value.storage_aux && mem_buffer_pool(entry->value.storage_aux) != &env->arena &&
                mem_buffer_pool(entry->value.storage_aux) != seen->owner_arena)
                total = toad_add_bytes_sat(total, mem_buffer_used(entry->value.storage_aux));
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

static void toad_release_value(toad_value_t *value, toad_release_state_t *state) {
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
    hash_map_raw_destroy_storage(&vars->map);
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

    /* Module scopes can own definitions created after the scope itself.
     * Keep every snapshot header alive while releasing cross-references. */
    toad_closure_chain_acquire();
    toad_env_t *chain = env->next_closure;
    env->next_closure = NULL;
    toad_closure_chain_release();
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
        out->storage = out->storage_aux = NULL;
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
               vstr_eq(lhs.data.enum_val.type_name, rhs.data.enum_val.type_name);
    if (lhs.type == TOAD_VAL_NULL && rhs.type == TOAD_VAL_NULL)
        return 1;

    return lhs.type == rhs.type;
}

static int is_private_member_name(const char *member) {
    return member && member[0] == '_';
}

toad_class_t *eval_current_class(toad_env_t *env);
static int can_access_private_member(toad_env_t *env,
                                     const toad_node_t *object_node);

static int toad_class_is_subclass_of(toad_class_t *klass, toad_class_t *base) {
    for (toad_class_t *curr = klass; curr; curr = curr->prototype) {
        if (curr == base) return 1;
    }
    return 0;
}

static int can_access_declared_member(toad_env_t *env, toad_class_t *owner_class,
                                      int access_level) {
    if (access_level == TOAD_ACCESS_PUBLIC) return 1;
    if (!owner_class) return 0;

    toad_class_t *current_class = eval_current_class(env);
    if (!current_class) return 0;
    if (current_class == owner_class) return 1;
    if (access_level == TOAD_ACCESS_PROTECTED) {
        return toad_class_is_subclass_of(current_class, owner_class);
    }
    return 0;
}

int can_access_method(toad_env_t *env, toad_func_t *method,
                             const toad_node_t *object_node) {
    if (!method) return 0;
    if (is_private_member_name(method->name) &&
        !can_access_private_member(env, object_node)) {
        return 0;
    }
    return can_access_declared_member(env, method->owner_class, method->access_level);
}

toad_value_t throw_method_access_error(toad_env_t *env, const toad_node_t *node,
                                                const char *method_name,
                                                toad_func_t *method) {
    if ((method_name && is_private_member_name(method_name)) ||
        (method && method->access_level == TOAD_ACCESS_PRIVATE)) {
        return throw_error(env, node, "Private method '%s' is not accessible", method_name);
    }
    if (method && method->access_level == TOAD_ACCESS_PROTECTED) {
        return throw_error(env, node, "Protected method '%s' is not accessible", method_name);
    }
    return throw_error(env, node, "Method '%s' is not accessible", method_name);
}

toad_value_t throw_field_access_error(toad_env_t *env, const toad_node_t *node,
                                               const char *field_name, int access_level) {
    if ((field_name && is_private_member_name(field_name)) ||
        access_level == TOAD_ACCESS_PRIVATE) {
        return throw_error(env, node, "Private field '%s' is not accessible", field_name);
    }
    if (access_level == TOAD_ACCESS_PROTECTED) {
        return throw_error(env, node, "Protected field '%s' is not accessible", field_name);
    }
    return throw_error(env, node, "Field '%s' is not accessible", field_name);
}

int can_access_declared_field(toad_env_t *env, toad_class_t *owner_class,
                                     int access_level,
                                     const toad_node_t *object_node,
                                     const char *field_name) {
    if (is_private_member_name(field_name) &&
        !can_access_private_member(env, object_node)) {
        return 0;
    }
    return can_access_declared_member(env, owner_class, access_level);
}

static int can_access_private_member(toad_env_t *env,
                                     const toad_node_t *object_node) {
    if (!object_node) return 0;
    if (object_node->type == TOAD_NODE_THIS) return 1;
    if (object_node->type != TOAD_NODE_VARIABLE) return 0;

    toad_class_t *current_class = eval_current_class(env);
    const char *name = object_node->data.variable.name;
    if (!current_class || !name) return 0;

    if (current_class->name && strcmp(current_class->name, name) == 0) return 1;

    toad_value_t value = toad_env_get(env, name);
    return value.type == TOAD_VAL_CLASS &&
           value.data.class_val.klass == current_class;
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

toad_value_t eval_call_frame(toad_func_t *func, size_t argc, toad_value_t *args,
                             toad_env_t *parent_env, toad_env_t *caller_env,
                             toad_instance_t *receiver, const mc_ctx_t *map_receiver,
                             const toad_node_t *site) {
    toad_value_t zero = { .type = TOAD_VAL_NUMBER, .data.number = 0.0 };
    size_t frame_bytes;
    int frame_entered = 0;
    if (!func || !func->is_script || !parent_env || !caller_env) return zero;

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

    toad_call_frame_t *frame = malloc(sizeof(*frame));
    if (!frame) {
        caller_env->aborted = 1;
        caller_env->curr_recursion--;
        if (frame_entered)
            (void)caller_env->safe_point(caller_env->safe_point_user_data,
                                         TOAD_SAFE_POINT_FUNCTION_LEAVE, frame_bytes);
        return zero;
    }

    /* The function may be rebound by a nested script while its body runs. */
    toad_env_t *definition = func->closure_env;
    toad_env_retain(definition);
    if (definition) parent_env = definition;
    toad_env_t *local_env = &frame->env;
    init_child(local_env, parent_env, frame);
    int generator = func->data.script.body && func->data.script.body->type == TOAD_NODE_BLOCK &&
                    func->data.script.body->data.block.is_generator;
    /* A suspended method may outlive both the call and its receiver binding. */
    if (receiver) {
        if (generator) toad_env_set_local(local_env, "this", toad_val_instance(receiver));
        else toad_env_set_local_borrowed(local_env, "this", toad_val_instance(receiver));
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
    for (size_t i=0; !typed && params && i<param_count; ++i)
        if (params[i] && params[i]->annotation) typed = 1;
    if (typed && !is_variadic && argc > param_count) {
        throw_error(local_env,func->data.script.body,"Type error: too many arguments");
        goto finish_call;
    }
    for (size_t i = 0; i < std_args; ++i) {
        toad_node_t *param = params ? params[i] : NULL;
        toad_node_t *binding_param = param;
        if (!binding_param) continue;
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
            pattern_state_t state = {.env = local_env, .owner = local_env};
            apply_pattern(binding_param, val, &state, contract, 1, 0);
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
        vstr_eq(local_result.data.enum_val.type_name, vstr_from_cstr(TOAD_ASYNC_HANDLE_TYPE))) {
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
        result = toad_value_clone_to_env(local_result, caller_env);
        if (returns && !caller_env->aborted &&
            !toad_materialize_elements(async_body ? returns->children : returns,&result,caller_env))
            toad_value_destroy(&result);
        if (local_env->flow == toad_FLOW_YIELD) caller_env->flow = toad_FLOW_YIELD;
    }
    toad_value_destroy(&local_result);
    toad_env_free(local_env);
    free(frame);
    toad_env_release(definition);
    if (frame_entered &&
        caller_env->safe_point(caller_env->safe_point_user_data,
                               TOAD_SAFE_POINT_FUNCTION_LEAVE, frame_bytes) != 0)
        caller_env->aborted = 1;
    return result;
}

static int grow_value_array(toad_value_t **vals, size_t *cap, size_t needed) {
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
    if (!value->storage && !value->storage_aux && !toad_value_is_object_like(value) &&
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
                (*actual == *cap && !grow_value_array(vals, cap, *actual + 1))) {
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
    if (!toad_size_add(*actual, length, &needed) || !grow_value_array(vals, cap, needed)) goto failed;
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
 * caller. Spread can change the count, so only heap storage is ever grown. */
toad_value_t *eval_call_args(toad_node_t **nodes, size_t count, toad_env_t *env,
                             size_t *out_count, toad_value_t *buffer) {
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
            if (actual == cap && (actual == SIZE_MAX || !grow_value_array(&vals, &cap, actual + 1)))
                goto failed;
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

toad_value_t *eval_expand_args(toad_node_t **nodes, size_t count, toad_env_t *env, size_t *out_count) {
    return eval_call_args(nodes, count, env, out_count, NULL);
}

toad_class_t *eval_current_class(toad_env_t *env) {
    while (env) {
        if (env->current_class) return env->current_class;
        env = env->parent;
    }
    return NULL;
}

static toad_func_t *eval_find_constructor(toad_class_t *klass) {
    while (klass) {
        if (klass->constructor) return klass->constructor;
        klass = klass->prototype;
    }
    return NULL;
}

toad_func_t *eval_find_constructor_typed(toad_class_t *klass, size_t argc,
                                                  toad_value_t *args) {
    toad_func_t *constructor = toad_class_lookup_constructor_typed(klass, argc, args);
    return constructor ? constructor : eval_find_constructor(klass);
}

/* Syntax, reflection metadata and instance data have the same lifetime as
 * their script owner. A retained value holds a small reference counted handle
 * in the root pool. This keeps the handle valid while cross-references are
 * dropped, even when an earlier object in a cycle was already destroyed. */
static int attach_object(toad_env_t *scope, toad_value_t object) {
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

/* Lists are prepended within each class. Reverse the complete chain to
 * evaluate base fields first and preserve declaration order within a class.
 * Keep deep inheritance off the native call stack. */
static int initialize_instance_fields(toad_instance_t *instance, toad_env_t *env) {
    toad_func_t *local[8], **fields = local;
    size_t count = 0;
    for (toad_class_t *k = instance->klass; k; k = k->prototype) {
        for (toad_func_t *fn = toad_class_initializers(k); fn; fn = fn->next) {
            if (count == SIZE_MAX / sizeof(*fields)) {
                throw_error(env, fn->data.script.body, "Too many field initializers");
                return 0;
            }
            if (count < sizeof(local) / sizeof(*local)) local[count] = fn;
            ++count;
        }
    }
    if (count > sizeof(local) / sizeof(*local)) {
        fields = malloc(count * sizeof(*fields));
        if (!fields) {
            throw_error(env, NULL, "Cannot allocate field initializer list");
            return 0;
        }
        size_t i = 0;
        for (toad_class_t *k = instance->klass; k; k = k->prototype)
            for (toad_func_t *fn = toad_class_initializers(k); fn; fn = fn->next)
                fields[i++] = fn;
    }
    int ok = 1;
    while (count && ok) {
        toad_func_t *fn = fields[--count];
        toad_class_t *owner = NULL;
        toad_class_get_instance_field_access(instance->klass, fn->name, &owner);
        if (owner != fn->owner_class) continue;
        toad_value_t value = eval_instance_script_method(instance, fn, 0, NULL, env);
        ok = !env->aborted && env->flow == toad_FLOW_NORMAL;
        if (ok) {
            char error[256];
            ok = toad_instance_set_field_checked(instance, fn->name, value, error, sizeof(error));
            if (!ok) throw_error(env, fn->data.script.body, "%s", error);
        }
        toad_value_destroy(&value);
    }
    if (fields != local) free(fields);
    return ok;
}

static toad_instance_t *new_script_instance(toad_env_t *env, toad_class_t *klass,
                                            const toad_type_t *arguments) {
    /* A native class still follows the native arena contract. */
    if (!toad_object_storage(toad_val_class(klass))) {
        toad_instance_t *instance = toad_instance_create(klass, &env->arena);
        if (instance && (!toad_bind_instance_types(instance, arguments, env) ||
                         !initialize_instance_fields(instance, env))) {
            toad_instance_destroy(instance);
            return NULL;
        }
        return instance;
    }
    toad_env_t *scope = new_capture_scope(env);
    if (scope && toad_env_bind_local(scope, "@class", toad_val_class(klass), 1, TOAD_BIND_STORE)) {
        toad_instance_t *instance = toad_instance_create(klass, &scope->arena);
        if (instance && attach_object(scope, toad_val_instance(instance)))
            return toad_bind_instance_types(instance, arguments, env) &&
                   initialize_instance_fields(instance, env) ? instance : NULL;
        if (instance) toad_instance_destroy(instance);
    }
    throw_error(env, NULL, "Cannot allocate instance of '%s'", klass->name);
    return NULL;
}

static toad_func_t *eval_make_class_func(toad_node_t *method_node,
                                           toad_class_t *klass,
                                           toad_env_t *class_closure) {
    if (!method_node || !klass || !class_closure) return NULL;

    toad_func_t *method_func =
        (toad_func_t *)mem_alloc(&class_closure->arena, sizeof(toad_func_t));
    if (!method_func) return NULL;

    method_func->name = method_node->data.method.name;
    method_func->is_script = 1;
    method_func->owner_class = klass;
    method_func->closure_env = class_closure;
    method_func->is_static_method = method_node->data.method.is_static;
    method_func->access_level = method_node->data.method.access_level;
    method_func->is_override = method_node->data.method.is_override;
    method_func->is_final = method_node->data.method.is_final;
    method_func->data.script.arg_params = method_node->data.method.arg_params;
    method_func->data.script.arg_count = method_node->data.method.arg_count;
    method_func->data.script.body = method_node->data.method.body;
    method_func->next = NULL;
    return method_func;
}

static int check_parent_method(toad_class_t *parent, toad_node_t *method_node,
                               toad_class_t *owner_class, toad_env_t *class_closure,
                               toad_env_t *env) {
    if (!parent && !method_node->data.method.is_override) return 1;

    toad_func_t signature;
    memset(&signature, 0, sizeof(signature));
    signature.name = method_node->data.method.name;
    signature.is_script = 1;
    signature.owner_class = owner_class;
    signature.closure_env = class_closure;
    signature.is_static_method = method_node->data.method.is_static;
    signature.data.script.arg_params = method_node->data.method.arg_params;
    signature.data.script.arg_count = method_node->data.method.arg_count;

    toad_func_t *target = toad_class_lookup_method_signature(parent, &signature);
    const char *name = signature.name;
    if (toad_accessor_kind(name)) name += TOAD_ACCESSOR_PREFIX_SIZE;
    if (method_node->data.method.is_override && !target &&
        !toad_class_declares_abstract(parent, &signature)) {
        throw_error(env, method_node, "Method '%s' is marked override but no parent method matches", name);
        return 0;
    }
    if (target && target->is_final) {
        throw_error(env, method_node, "Cannot override final method '%s'", name);
        return 0;
    }
    return 1;
}

/* Constructors can populate fields dynamically. Validate the final public
 * shape only once the most derived constructor and its super calls return. */
static toad_value_t checked_instance(toad_instance_t *instance, toad_env_t *env) {
    toad_value_t value = toad_val_instance(instance);
    for (toad_class_t *k = instance->klass; k; k = k->prototype) {
        const toad_type_t *shape = toad_instance_contract(instance, k);
        if (shape && !toad_check_value(shape, value, env, NULL, k->name))
            return (toad_value_t){.type = TOAD_VAL_NULL};
    }
    return value;
}

toad_value_t eval_class_value_instantiation(toad_class_t *klass, const char *class_name,
                                             toad_node_t **arg_nodes, size_t arg_count,
                                             const toad_node_t *site, toad_env_t *env) {
    toad_value_t zero = { .type = TOAD_VAL_NUMBER, .data.number = 0.0 };
    if (!klass || !env) return zero;

    if (toad_class_is_interface(klass)) {
        return throw_error(env, NULL, "Cannot instantiate interface '%s'", class_name);
    }
    if (toad_class_is_abstract(klass)) {
        return throw_error(env, NULL, "Cannot instantiate abstract class '%s'", class_name);
    }

    size_t actual_count = 0;
    const toad_type_t *signature = site->annotation;
    toad_value_t *args = eval_expand_args(arg_nodes, arg_count, env, &actual_count);
    if (env->flow != toad_FLOW_NORMAL || env->aborted ||
        (signature && !eval_checked_arguments(site, env, args, actual_count))) {
        toad_values_destroy(args, actual_count);
        free(args);
        return zero;
    }

    const toad_type_t *actuals = signature && signature->result ? signature->result->children : NULL;
    toad_instance_t *instance = new_script_instance(env, klass, actuals);
    if (!instance) {
        toad_values_destroy(args, actual_count);
        free(args);
        return zero;
    }

    toad_func_t *constructor = eval_find_constructor_typed(klass, actual_count, args);
    if (constructor) {
        toad_value_t result = eval_instance_script_method(instance, constructor, actual_count, args, env);
        toad_value_destroy(&result);

        if (env->flow != toad_FLOW_NORMAL || env->aborted) {
            toad_values_destroy(args, actual_count);
            free(args);
            return zero;
        }
    }

    toad_values_destroy(args, actual_count);
    free(args);
    return checked_instance(instance, env);
}

/* A resolver may escape the executor. Its private function retains a
 * ticket and a branch tag, without retaining the creator's environment. */
typedef struct {
    toad_node_t param, body, ret, value, call, ticket, failure;
    toad_node_t *parameter, *statement, *args[3];
} promise_body_t;

toad_value_t toad_promise_settler(toad_env_t *env, int64_t ticket, int reject) {
    if (!eval_node_tick(env)) return toad_val_num(0);
    toad_env_t *scope = new_capture_scope(env);
    promise_body_t *fn = scope ? mem_alloc(&scope->arena, sizeof(*fn)) : NULL;
    if (!fn) return throw_error(env, NULL, "Cannot create Promise callback");
    *fn = (promise_body_t){0};
    fn->param.type = fn->value.type = TOAD_NODE_VARIABLE;
    fn->param.data.variable.name = fn->value.data.variable.name = "@value";
    fn->parameter = &fn->param;
    fn->statement = &fn->ret;
    fn->body.type = TOAD_NODE_BLOCK;
    fn->body.data.block.statements = &fn->statement;
    fn->body.data.block.count = 1;
    fn->ret.type = TOAD_NODE_FLOW;
    fn->ret.data.flow.type = toad_TOKEN_RETURN;
    toad_value_t result = {.type = TOAD_VAL_FUNCTION, .ownership = TOAD_VALUE_BORROWED};
    result.data.function.arg_params = &fn->parameter;
    result.data.function.arg_count = 1;
    result.data.function.body = &fn->body;
    result.data.function.closure_env = scope;
    result.data.function.access_level = TOAD_ACCESS_PUBLIC;
    fn->ticket.type = fn->failure.type = TOAD_NODE_INTEGER;
    fn->ticket.data.integer = ticket;
    fn->failure.data.integer = reject;
    fn->args[0] = &fn->ticket;
    fn->args[1] = &fn->failure;
    fn->args[2] = &fn->value;
    fn->call.type = TOAD_NODE_FUNCTION_CALL;
    fn->call.data.function.name = TOAD_ASYNC_SETTLE_NAME;
    fn->call.data.function.arg_count = sizeof(fn->args) / sizeof(fn->args[0]);
    fn->call.data.function.args = fn->args;
    fn->param.optional_parameter = 1;
    fn->ret.data.flow.value = &fn->call;
    return result;
}

/* Each admission may synchronously call an executor which creates other
 * Promises. A nested call must restore the outer caller's borrowed site. */
static toad_value_t call_promise(toad_env_t *env, const toad_node_t *site,
                                  const char *name, size_t argc, toad_value_t *args) {
    toad_var_table_t *vars = env->vars;
    if (!vars) return throw_error(env, site, "Promise: missing caller scope");
    const toad_node_t *saved = vars->promise_site;
    vars->promise_site = site;
    toad_value_t result = toad_call_internal(name, argc, args, env);
    vars->promise_site = saved;
    return result;
}

static toad_value_t construct_promise(const toad_node_t *site, toad_env_t *env) {
    if (!toad_registered_function(env, TOAD_ASYNC_PROMISE_NAME, 0))
        return throw_error(env, site, "Promise: task scheduler is unavailable");
    if (site->type_args && site->type_args->next)
        return throw_error(env, site, "Promise accepts one type argument");
    size_t argc = 0;
    toad_value_t buffer[TOAD_INLINE_ARGS];
    toad_value_t *args = eval_call_args(site->data.new_expr.args, site->data.new_expr.arg_count,
                                       env, &argc, buffer);
    if (!args) return toad_val_num(0);
    toad_value_t result = toad_val_num(0);
    if (argc != 1) result = throw_error(env, site, "Promise expects one executor");
    else result = call_promise(env, site, TOAD_ASYNC_PROMISE_NAME, argc, args);
    toad_values_destroy(args, argc);
    if (args != buffer) free(args);
    return result;
}

toad_value_t eval_class_instantiation(const toad_node_t *site, toad_env_t *env) {
    const char *class_name = site->data.new_expr.class_name;
    toad_value_t zero = { .type = TOAD_VAL_NUMBER, .data.number = 0.0 };
    if (!class_name || !env) return zero;

    toad_class_t *klass = NULL;
    toad_value_t class_value = toad_env_get(env, class_name);
    if (class_value.type == TOAD_VAL_CLASS) {
        klass = class_value.data.class_val.klass;
    }
    if (!klass) {
        if (!strcmp(class_name, "Promise") && !toad_env_has(env, class_name))
            return construct_promise(site, env);
        return throw_error(env, NULL, "Undefined class '%s'", class_name);
    }

    return eval_class_value_instantiation(klass, class_name, site->data.new_expr.args,
                                          site->data.new_expr.arg_count, site, env);
}

toad_value_t eval_script_function(toad_func_t *func, size_t argc, toad_value_t *args,
                                   toad_env_t *parent_env, toad_env_t *caller_env) {
    return eval_call_frame(func, argc, args, parent_env, caller_env, NULL, NULL, NULL);
}

toad_value_t eval_instance_script_method(toad_instance_t *instance, toad_func_t *method,
                                          size_t argc, toad_value_t *args, toad_env_t *env) {
    if (!instance) return toad_val_num(0);
    return eval_call_frame(method, argc, args, env, env, instance, NULL, NULL);
}

/* A property can rebind the last script reference to its own receiver.
 * Keep it alive while the accessor runs. The call frame owns its result. */
static toad_value_t call_accessor(const toad_property_t *property, toad_instance_t *instance,
                                  toad_value_t *input, toad_env_t *env, const toad_node_t *receiver) {
    toad_func_t *method = input ? property->setter : property->getter;
    toad_value_t owner = toad_value_retain(instance ? toad_val_instance(instance)
                                                    : toad_val_class(method->owner_class));
    toad_value_t result = instance
        ? eval_instance_script_method(instance, method, input ? 1 : 0, input, env)
        : eval_script_function(method, input ? 1 : 0, input, env, env);
    if (!input && instance && !env->aborted && env->flow == toad_FLOW_NORMAL) {
        /* Admission compares signatures without calling the getter. Validate
         * its actual value while the class still owns the declared shape. */
        const char *key = property->name;
        const toad_type_t *required = toad_member_type(instance->klass, instance, key);
        const toad_type_t *bound = NULL;
        if (receiver && receiver->type == TOAD_NODE_VARIABLE) {
            const char *name = receiver->data.variable.name;
            bound = toad_env_annotation(env, name);
            if (bound) {
                toad_value_t current = toad_env_get(env, name);
                if (current.type != TOAD_VAL_INSTANCE || current.data.instance_val.instance != instance)
                    bound = NULL;
                else if (!toad_project_element(env, receiver, name, &bound, current, key, 0, 0))
                    bound = NULL;
            }
        }
        const toad_type_t *contracts[] = {required, bound};
        for (size_t i = 0; i < 2 && !env->aborted && env->flow == toad_FLOW_NORMAL; ++i) {
            const toad_type_t *type = contracts[i];
            if (!type || (type->optional && result.type == TOAD_VAL_NULL)) continue;
            if (!toad_check_value(type, result, env, receiver, key) ||
                !toad_materialize_elements(type, &result, env)) break;
        }
        if (env->aborted || env->flow != toad_FLOW_NORMAL) {
            toad_value_destroy(&result);
            result = toad_val_num(0);
        }
    }
    toad_value_destroy(&owner);
    return result;
}

toad_value_t toad_read_property(const toad_property_t *property, toad_instance_t *instance,
                                toad_env_t *env, const toad_node_t *receiver) {
    toad_func_t *method = property->getter;
    if (!method) return throw_error(env, receiver, "Property '%s' is write-only", property->name);
    if (!can_access_declared_field(env, method->owner_class, method->access_level, receiver,
                                   property->name))
        return throw_field_access_error(env, receiver, property->name, method->access_level);
    return call_accessor(property, instance, NULL, env, receiver);
}

/* Select before the arguments. Returning true means a field or property
 * handled this call, including a failed read. The caller owns the value. */
int toad_select_callable_member(toad_value_t receiver, const char *name, const toad_node_t *site,
                                toad_env_t *env, toad_value_t *callee) {
    toad_instance_t *self = receiver.type == TOAD_VAL_INSTANCE ? receiver.data.instance_val.instance : NULL;
    toad_class_t *klass = self ? self->klass : receiver.data.class_val.klass;
    const toad_property_t *property = toad_class_property(klass, name, !self);
    if (property) {
        *callee = toad_read_property(property, self, env, site);
        return 1;
    }
    if (!toad_callable_field(klass, self, name, callee)) return 0;
    toad_class_t *owner = NULL;
    int access = self ? toad_class_get_instance_field_access(klass, name, &owner)
                      : toad_class_get_static_field_access(klass, name, &owner);
    if (!can_access_declared_field(env, owner, access, site, name))
        *callee = throw_field_access_error(env, site, name, access);
    else *callee = toad_value_retain(*callee);
    return 1;
}

int toad_write_property(const toad_property_t *property, toad_instance_t *instance,
                        toad_value_t *input, toad_env_t *env, const toad_node_t *receiver) {
    toad_func_t *method = property->setter;
    if (!method) {
        throw_error(env, receiver, "Property '%s' is read-only", property->name);
        return 0;
    }
    if (!can_access_declared_field(env, method->owner_class, method->access_level, receiver,
                                   property->name)) {
        throw_field_access_error(env, receiver, property->name, method->access_level);
        return 0;
    }
    toad_value_t result = call_accessor(property, instance, input, env, receiver);
    toad_value_destroy(&result);
    return !env->aborted && env->flow == toad_FLOW_NORMAL;
}

static int initializer_uses_receiver(const toad_node_t *node);

toad_value_t eval_class_def_node(const toad_node_t *node, toad_env_t *env) {
    toad_value_t zero = { .type = TOAD_VAL_NUMBER, .data.number = 0.0 };
    if (!node || !env || node->type != TOAD_NODE_CLASS_DEF) return zero;

    const char *class_name = node->data.class_def.name;
    if (!class_name) return zero;

    toad_class_t *parent = NULL;
    if (node->data.class_def.parent_name) {
        toad_value_t parent_value = toad_env_get(env, node->data.class_def.parent_name);
        if (parent_value.type == TOAD_VAL_CLASS) {
            parent = parent_value.data.class_val.klass;
        }
        if (!parent) {
            return throw_error(env, node, "Undefined parent class '%s'",
                               node->data.class_def.parent_name);
        }
    }

    toad_env_t *class_closure = toad_capture_function(env, node);
    if (!class_closure) return throw_error(env, node, "Cannot capture class scope");
    class_closure->is_class_closure = 1;
    toad_class_t *klass = toad_class_create(&class_closure->arena, class_name,
                                            node->data.class_def.constructor,
                                            node->data.class_def.methods,
                                            node->data.class_def.method_count);
    if (!klass || !attach_object(class_closure, toad_val_class(klass))) {
        if (klass) toad_class_destroy(klass);
        return throw_error(env, node, "Cannot allocate class '%s'", class_name);
    }
    if (!var_local(class_closure->vars, class_name) &&
        !toad_env_bind_local(class_closure, class_name, toad_val_class(klass), 1, TOAD_BIND_BORROW))
        return throw_error(env, node, "Cannot bind class '%s'", class_name);
    toad_class_set_abstract(klass, node->data.class_def.is_abstract);
    toad_class_set_interface(klass, node->data.class_def.is_interface);
    toad_node_t *definition = toad_node_copy(node, &class_closure->arena);
    if (!definition) return throw_error(env, node, "Cannot copy class definition");
    toad_class_link_definition(klass, definition);
    node = definition;
    toad_type_t *shape = toad_class_interfaces(node);
    if (!node->data.class_def.is_interface && shape && shape->kind == TOAD_TYPE_RECORD)
        toad_class_link_contract(klass, shape);

    if (parent) {
        const toad_node_t *parent_def = toad_class_type_definition(parent);
        const toad_type_t *base = toad_class_base_type(node);
        const toad_type_t *formal = parent_def ? parent_def->type_args : NULL;
        const toad_type_t *actual = base ? base->children : NULL;
        while (formal && actual) {
            formal = formal->next;
            actual = actual->next;
        }
        if (formal || actual)
            return throw_error(env, node, "Wrong number of type arguments for '%s'", parent->name);
    }

    if (parent && toad_class_is_final(parent)) {
        return throw_error(env, node, "Cannot extend final class '%s'",
                           parent->name ? parent->name : "<class>");
    }

    if (parent) {
        if (!toad_env_bind_local(class_closure, "@base", toad_val_class(parent), 1, TOAD_BIND_STORE))
            return throw_error(env, node, "Cannot retain parent class");
        toad_class_set_prototype(klass, parent);
    }

    if (node->data.class_def.constructor) {
        toad_node_t *ctor = node->data.class_def.constructor;
        toad_func_t *ctor_func = (toad_func_t *)mem_alloc(&class_closure->arena, sizeof(toad_func_t));
        if (ctor_func) {
            ctor_func->name = "constructor";
            ctor_func->is_script = 1;
            ctor_func->owner_class = klass;
            ctor_func->closure_env = class_closure;
            ctor_func->is_static_method = 0;
            ctor_func->access_level = TOAD_ACCESS_PUBLIC;
            ctor_func->is_override = 0;
            ctor_func->is_final = 0;
            ctor_func->data.script.arg_params = ctor->data.func_def.arg_params;
            ctor_func->data.script.arg_count = ctor->data.func_def.arg_count;
            ctor_func->data.script.body = ctor->data.func_def.body;
            ctor_func->next = NULL;
            klass->constructor = ctor_func;
            toad_class_add_constructor(klass, ctor_func);
        }
    }

    for (size_t i = 0; i < node->data.class_def.method_count; ++i) {
        toad_node_t *method_node = node->data.class_def.methods[i];
        if (method_node->type == TOAD_NODE_FIELD_DECL) {
            if (toad_class_property(parent, method_node->data.field_decl.name,
                                    method_node->data.field_decl.is_static))
                return throw_error(env, method_node, "Field '%s' conflicts with inherited accessor",
                                   method_node->data.field_decl.name);
            toad_node_t *initial = method_node->data.field_decl.initializer;
            int deferred = !method_node->data.field_decl.is_static && initial &&
                           (node->type_args || initial->type == TOAD_NODE_FUNCTION_EXPRESSION ||
                            initializer_uses_receiver(initial));
            if (deferred && !toad_class_add_initializer(klass, method_node, class_closure))
                return throw_error(env, method_node, "Cannot retain field initializer '%s'",
                                   method_node->data.field_decl.name);
            toad_value_t field_value = {.type = TOAD_VAL_NULL};
            if (initial && !deferred) {
                field_value = toad_env_eval_node(initial, env);
                if (env->flow != toad_FLOW_NORMAL || env->aborted) return zero;
            }

            if (method_node->annotation && initial && !deferred &&
                (!toad_check_value(method_node->annotation, field_value, env, method_node,
                                   method_node->data.field_decl.name) ||
                 !eval_preserve_borrowed(&field_value, env) ||
                 !toad_materialize_elements(method_node->annotation, &field_value, env))) {
                toad_value_destroy(&field_value);
                return zero;
            }
            if (method_node->data.field_decl.is_static) {
                if (!toad_class_declare_static_field_typed(
                        klass, method_node->data.field_decl.name,
                        method_node->data.field_decl.declared_type, field_value,
                        method_node->data.field_decl.access_level)) {
                    toad_value_destroy(&field_value);
                    return throw_error(env, method_node,
                                       "Invalid default value for static field '%s'",
                                       method_node->data.field_decl.name);
                }
            } else {
                if (!toad_class_declare_instance_field_typed(
                        klass, method_node->data.field_decl.name,
                        method_node->data.field_decl.declared_type, field_value,
                        initial && !deferred, method_node->data.field_decl.access_level)) {
                    toad_value_destroy(&field_value);
                    return throw_error(env, method_node, "Cannot declare instance field '%s'",
                                       method_node->data.field_decl.name);
                }
            }
            toad_value_destroy(&field_value);
            if (!toad_class_link_field_type(klass, method_node))
                return throw_error(env, method_node, "Cannot retain field type '%s'",
                                   method_node->data.field_decl.name);
            continue;
        }
        if (method_node->type != TOAD_NODE_METHOD) continue;

        if (method_node->data.method.name &&
            strcmp(method_node->data.method.name, "constructor") == 0) {
            if (method_node->data.method.is_abstract) {
                return throw_error(env, method_node, "Constructor cannot be abstract");
            }
            toad_func_t *ctor_func =
                eval_make_class_func(method_node, klass, class_closure);
            if (!ctor_func) return throw_error(env, method_node, "Cannot allocate constructor");
            ctor_func->access_level = TOAD_ACCESS_PUBLIC;
            ctor_func->is_static_method = 0;
            toad_class_add_constructor(klass, ctor_func);
            continue;
        }

        if (parent) {
            const char *name = method_node->data.method.name;
            int is_static = method_node->data.method.is_static;
            if (toad_accessor_kind(name)) {
                name += TOAD_ACCESSOR_PREFIX_SIZE;
                toad_class_t *field_owner = NULL;
                if (is_static) toad_class_get_static_field_access(parent, name, &field_owner);
                else toad_class_get_instance_field_access(parent, name, &field_owner);
                if (field_owner || toad_class_lookup_method(parent, name, is_static))
                    return throw_error(env, method_node,
                                       "Accessor '%s' conflicts with inherited member", name);
            } else if (toad_class_property(parent, name, is_static)) {
                return throw_error(env, method_node,
                                   "Method '%s' conflicts with inherited accessor", name);
            }
        }
        if (!check_parent_method(parent, method_node, klass, class_closure, env)) return zero;

        if (method_node->data.method.is_abstract) {
            if (method_node->optional_parameter) continue;
            toad_class_add_abstract_method_signature(
                klass, method_node->data.method.name,
                method_node->data.method.arg_params,
                method_node->data.method.arg_count,
                class_closure,
                method_node->data.method.is_static);
            continue;
        }

        toad_func_t *method_func =
            eval_make_class_func(method_node, klass, class_closure);
        if (!method_func) return throw_error(env, method_node, "Cannot allocate method");

        if (!toad_class_register_method(klass, method_node->data.method.name, method_func,
                                        method_node->data.method.is_static))
            return throw_error(env, method_node, "Cannot register method '%s'", method_func->name);
    }

    for (size_t i = 0; i < node->data.class_def.interface_count; ++i) {
        const char *interface_name = node->data.class_def.interface_names[i];
        toad_value_t interface_value = interface_name
            ? toad_env_get(env, interface_name)
            : zero;
        if (interface_value.type != TOAD_VAL_CLASS) {
            return throw_error(env, node, "Undefined interface '%s'",
                               interface_name ? interface_name : "<unknown>");
        }

        toad_class_t *interface_class = interface_value.data.class_val.klass;
        if (!toad_class_is_interface(interface_class)) {
            return throw_error(env, node, "Class '%s' is not an interface",
                               interface_name ? interface_name : "<unknown>");
        }
        char dependency[48];
        snprintf(dependency, sizeof(dependency), "@interface.%zu", i);
        if (!toad_env_bind_local(class_closure, dependency, interface_value, 1, TOAD_BIND_STORE))
            return throw_error(env, node, "Cannot retain interface '%s'", interface_name);
        toad_class_add_interface(klass, interface_class);
        toad_class_add_abstract_methods_from(klass, interface_class);
    }
    toad_class_finalize_abstract_methods(klass);
    toad_class_set_final(klass, node->data.class_def.is_final);
    if (!toad_class_finalize_cmeta(klass) ||
        !toad_class_finalize_cmeta_data(klass)) {
        return throw_error(env, node,
                           "Failed to finalize CMeta reflection for class '%s'",
                           class_name);
    }

    toad_env_register_class(env, class_name, klass);
    return zero;
}

static toad_value_t *numeric_args_to_values(size_t argc, const double *argv) {
    if (argc == 0) return NULL;
    if (argc > SIZE_MAX / sizeof(toad_value_t)) return NULL;
    toad_value_t *args = (toad_value_t *)calloc(argc, sizeof(toad_value_t));
    if (!args) return NULL;
    for (size_t i = 0; i < argc; ++i) {
        args[i] = toad_val_num(argv ? argv[i] : 0.0);
    }
    return args;
}

static toad_value_t *numeric_args_to_values_buffer(size_t argc, const double *argv,
                                                     toad_value_t *stack_args,
                                                     size_t stack_cap, int *needs_free) {
    if (needs_free) *needs_free = 0;
    if (argc == 0) return NULL;

    toad_value_t *args = stack_args;
    if (argc > stack_cap) {
        size_t bytes;
        if (!toad_size_mul(argc, sizeof(toad_value_t), &bytes)) return NULL;
        args = (toad_value_t *)malloc(bytes);
        if (!args) return NULL;
        if (needs_free) *needs_free = 1;
    }

    for (size_t i = 0; i < argc; ++i) {
        args[i] = toad_val_num(argv ? argv[i] : 0.0);
    }
    return args;
}

TOAD_C_API toad_value_t toad_oop_define_class(const toad_node_t *node, toad_env_t *env) {
    return eval_class_def_node(node, env);
}

TOAD_C_API toad_value_t toad_oop_alias_class(const char *target_name, const char *source_name,
                                                toad_env_t *env) {
    toad_value_t zero = { .type = TOAD_VAL_NUMBER, .data.number = 0.0 };
    if (!target_name || !source_name || !env) return zero;

    toad_class_t *klass = NULL;
    toad_value_t source_value = toad_env_get(env, source_name);
    if (source_value.type == TOAD_VAL_CLASS) klass = source_value.data.class_val.klass;

    if (!klass) return throw_error(env, NULL, "Undefined class '%s'", source_name);

    toad_value_t class_value = toad_val_class(klass);
    toad_env_set(env, target_name, class_value);
    return class_value;
}

TOAD_C_API toad_value_t toad_oop_instantiate_numeric(const char *class_name, size_t argc,
                                                        const double *argv, toad_env_t *env) {
    toad_value_t zero = { .type = TOAD_VAL_NUMBER, .data.number = 0.0 };
    if (!class_name || !env) return zero;

    toad_class_t *klass = NULL;
    toad_value_t class_value = toad_env_get(env, class_name);
    if (class_value.type == TOAD_VAL_CLASS) klass = class_value.data.class_val.klass;
    if (!klass) return throw_error(env, NULL, "Undefined class '%s'", class_name);
    if (toad_class_is_interface(klass)) {
        return throw_error(env, NULL, "Cannot instantiate interface '%s'", class_name);
    }
    if (toad_class_is_abstract(klass)) {
        return throw_error(env, NULL, "Cannot instantiate abstract class '%s'", class_name);
    }

    toad_instance_t *instance = new_script_instance(env, klass, NULL);
    if (!instance) return zero;

    toad_value_t *args = numeric_args_to_values(argc, argv);
    if (argc > 0 && !args) return zero;

    toad_func_t *constructor = eval_find_constructor_typed(klass, argc, args);
    if (constructor) {
        toad_value_t result = eval_instance_script_method(instance, constructor, argc, args, env);
        toad_value_destroy(&result);
    }

    free(args);
    if (env->flow != toad_FLOW_NORMAL || env->aborted) return zero;
    return checked_instance(instance, env);
}

TOAD_C_API toad_value_t toad_oop_instantiate_class_value(toad_value_t class_value,
                                                            const char *class_name, size_t argc,
                                                            toad_value_t *args,
                                                            toad_env_t *env) {
    toad_value_t zero = { .type = TOAD_VAL_NUMBER, .data.number = 0.0 };
    if (class_value.type != TOAD_VAL_CLASS || !class_value.data.class_val.klass || !env) {
        return zero;
    }

    toad_class_t *klass = class_value.data.class_val.klass;
    if (toad_class_is_interface(klass)) {
        return throw_error(env, NULL, "Cannot instantiate interface '%s'",
                           class_name ? class_name : "<class>");
    }
    if (toad_class_is_abstract(klass)) {
        return throw_error(env, NULL, "Cannot instantiate abstract class '%s'",
                           class_name ? class_name : "<class>");
    }

    toad_instance_t *instance = new_script_instance(env, klass, NULL);
    if (!instance) return zero;

    toad_func_t *constructor = eval_find_constructor_typed(klass, argc, args);
    if (constructor) {
        toad_value_t result = eval_instance_script_method(instance, constructor, argc, args, env);
        toad_value_destroy(&result);
    }

    if (env->flow != toad_FLOW_NORMAL || env->aborted) return zero;
    return checked_instance(instance, env);
}

TOAD_C_API toad_value_t toad_oop_call_method_checked_numeric(
    const char *object_name, const char *method_name, const toad_node_t *object_node,
    size_t argc, const double *argv, toad_env_t *env) {
    toad_value_t zero = { .type = TOAD_VAL_NUMBER, .data.number = 0.0 };
    toad_value_t *args = numeric_args_to_values(argc, argv);
    if (argc > 0 && !args) return zero;

    toad_value_t result = toad_oop_call_method_checked_values(
        object_name, method_name, object_node, argc, args, env);
    free(args);
    return result;
}

TOAD_C_API toad_value_t toad_oop_call_method_checked_values(
    const char *object_name, const char *method_name, const toad_node_t *object_node,
    size_t argc, toad_value_t *args, toad_env_t *env) {
    toad_value_t zero = { .type = TOAD_VAL_NUMBER, .data.number = 0.0 };
    if (!object_name || !method_name || !env || (argc > 0 && !args)) return zero;

    toad_value_t object = toad_env_get(env, object_name);
    toad_value_t result = zero;
    toad_value_t callee;
    if ((object.type == TOAD_VAL_INSTANCE || object.type == TOAD_VAL_CLASS) &&
        toad_select_callable_member(object, method_name, object_node, env, &callee)) {
        if (!env->aborted && env->flow == toad_FLOW_NORMAL &&
            !eval_callable_value(callee, method_name, argc, args, env, NULL, &result))
            result = throw_error(env, object_node, "Property '%s' is not callable", method_name);
        toad_value_destroy(&callee);
        return result;
    }
    if (object.type == TOAD_VAL_INSTANCE) {
        toad_instance_t *instance = object.data.instance_val.instance;
        toad_func_t *method =
            toad_class_lookup_method_typed(instance->klass, method_name, 0, argc, args);
        if (!method) {
            result = throw_error(env, NULL, "Instance has no method '%s'", method_name);
        } else if (!can_access_method(env, method, object_node)) {
            result = throw_method_access_error(env, object_node, method_name, method);
        } else {
            result = eval_instance_script_method(instance, method, argc, args, env);
        }
    } else if (object.type == TOAD_VAL_CLASS) {
        toad_class_t *klass = object.data.class_val.klass;
        toad_func_t *method =
            toad_class_lookup_method_typed(klass, method_name, 1, argc, args);
        if (!method) {
            result = throw_error(env, NULL, "Class has no static method '%s'", method_name);
        } else if (!can_access_method(env, method, object_node)) {
            result = throw_method_access_error(env, object_node, method_name, method);
        } else {
            result = eval_script_function(method, argc, args, env, env);
        }
    } else {
        result = throw_error(env, NULL, "Method call '%s' is invalid for %s", method_name,
                             type_name(object.type));
    }

    return result;
}

TOAD_C_API toad_value_t toad_oop_call_method_checked_value_nodes(
    const char *object_name, const char *method_name, const toad_node_t *object_node,
    const toad_node_t *call_node, toad_env_t *env) {
    toad_value_t zero = { .type = TOAD_VAL_NUMBER, .data.number = 0.0 };
    if (!call_node || call_node->type != TOAD_NODE_MEMBER_CALL || !env) return zero;

    size_t actual_count = 0;
    toad_value_t *args = eval_expand_args(call_node->data.member_call.args,
                                            call_node->data.member_call.arg_count,
                                            env, &actual_count);
    if (!args && actual_count == 0) return zero;

    toad_value_t result = toad_oop_call_method_checked_values(
        object_name, method_name, object_node, actual_count, args, env);
    free(args);
    return result;
}

static const cmeta_type_desc *oop_admit_receiver_type(
    toad_class_t *klass);

TOAD_C_API toad_value_t toad_oop_call_method_numeric(const char *object_name,
                                                        const char *method_name, size_t argc,
                                                        const double *argv, toad_env_t *env) {
    return toad_oop_call_method_checked_numeric(object_name, method_name, NULL, argc, argv,
                                                  env);
}

TOAD_C_API toad_value_t toad_oop_call_method_mono_checked_numeric(
    const char *object_name, const char *expected_class_name, const char *method_name,
    const toad_node_t *object_node, size_t argc, const double *argv, toad_env_t *env) {
    toad_value_t zero = { .type = TOAD_VAL_NUMBER, .data.number = 0.0 };
    if (!object_name || !expected_class_name || !method_name || !env) return zero;

    toad_value_t object = toad_env_get(env, object_name);
    toad_class_t *expected_class = NULL;
    toad_value_t class_value = toad_env_get(env, expected_class_name);
    if (class_value.type == TOAD_VAL_CLASS) expected_class = class_value.data.class_val.klass;

    if (object.type == TOAD_VAL_INSTANCE && expected_class &&
        object.data.instance_val.instance->klass == expected_class &&
        oop_admit_receiver_type(expected_class) != NULL) {
        toad_value_t *args = numeric_args_to_values(argc, argv);
        if (argc > 0 && !args) return zero;

        toad_func_t *method =
            toad_class_lookup_method_typed(expected_class, method_name, 0, argc, args);
        if (!method) {
            free(args);
            return throw_error(env, NULL, "Instance has no method '%s'", method_name);
        }
        if (!can_access_method(env, method, object_node)) {
            free(args);
            return throw_method_access_error(env, object_node, method_name, method);
        }

        toad_value_t result =
            eval_instance_script_method(object.data.instance_val.instance, method, argc, args, env);
        free(args);
        return result;
    }

    return toad_oop_call_method_checked_numeric(object_name, method_name, object_node, argc,
                                                  argv, env);
}

TOAD_C_API toad_value_t toad_oop_call_method_mono_checked_value_nodes(
    const char *object_name, const char *expected_class_name, const char *method_name,
    const toad_node_t *object_node, const toad_node_t *call_node, toad_env_t *env) {
    toad_value_t zero = { .type = TOAD_VAL_NUMBER, .data.number = 0.0 };
    if (!object_name || !expected_class_name || !method_name || !call_node || !env) return zero;
    if (call_node->type != TOAD_NODE_MEMBER_CALL) return zero;

    size_t actual_count = 0;
    toad_value_t *args = eval_expand_args(call_node->data.member_call.args,
                                            call_node->data.member_call.arg_count,
                                            env, &actual_count);
    if (!args && actual_count == 0) return zero;

    toad_value_t object = toad_env_get(env, object_name);
    toad_class_t *expected_class = NULL;
    toad_value_t class_value = toad_env_get(env, expected_class_name);
    if (class_value.type == TOAD_VAL_CLASS) expected_class = class_value.data.class_val.klass;

    toad_value_t result = zero;
    if (object.type == TOAD_VAL_INSTANCE && expected_class &&
        object.data.instance_val.instance->klass == expected_class &&
        oop_admit_receiver_type(expected_class) != NULL) {
        toad_func_t *method =
            toad_class_lookup_method_typed(expected_class, method_name, 0,
                                             actual_count, args);
        if (!method) {
            result = throw_error(env, NULL, "Instance has no method '%s'", method_name);
        } else if (!can_access_method(env, method, object_node)) {
            result = throw_method_access_error(env, object_node, method_name, method);
        } else {
            result = eval_instance_script_method(object.data.instance_val.instance, method,
                                                 actual_count, args, env);
        }
    } else {
        result = toad_oop_call_method_checked_values(object_name, method_name, object_node,
                                                       actual_count, args, env);
    }

    free(args);
    return result;
}

TOAD_C_API toad_value_t toad_oop_call_method_mono_numeric(const char *object_name,
                                                              const char *expected_class_name,
                                                              const char *method_name, size_t argc,
                                                              const double *argv,
                                                              toad_env_t *env) {
    return toad_oop_call_method_mono_checked_numeric(object_name, expected_class_name,
                                                       method_name, NULL, argc, argv, env);
}

static const cmeta_type_desc *oop_admit_receiver_type(
    toad_class_t *klass) {
    const cmeta_type_desc *type;

    if (!klass || !toad_class_finalize_cmeta(klass))
        return NULL;
    type = toad_class_cmeta_type(klass);
    return cmeta_type_desc_valid(type) ? type : NULL;
}

static uint64_t oop_method_arg_signature(size_t argc, const toad_value_t *args) {
    uint64_t hash = 1469598103934665603ULL;
    hash ^= (uint64_t)argc;
    hash *= 1099511628211ULL;

    for (size_t i = 0; i < argc; ++i) {
        uint64_t part = (uint64_t)args[i].type;
        if (args[i].type == TOAD_VAL_INSTANCE && args[i].data.instance_val.instance &&
            args[i].data.instance_val.instance->klass) {
            part = (part << 32) ^ args[i].data.instance_val.instance->klass->type_id;
        } else if (args[i].type == TOAD_VAL_CLASS && args[i].data.class_val.klass) {
            part = (part << 32) ^ args[i].data.class_val.klass->type_id;
        }
        hash ^= part;
        hash *= 1099511628211ULL;
    }

    return hash ? hash : 1;
}

TOAD_C_API toad_value_t toad_oop_call_method_cached_checked_numeric(
    const char *object_name, const char *method_name, toad_oop_method_cache_t *cache,
    const toad_node_t *object_node, size_t argc, const double *argv, toad_env_t *env) {
    toad_value_t zero = { .type = TOAD_VAL_NUMBER, .data.number = 0.0 };
    if (!object_name || !method_name || !env) return zero;

    toad_value_t object = toad_env_get(env, object_name);

    toad_class_t *klass = NULL;
    int is_static = 0;
    if (object.type == TOAD_VAL_INSTANCE) {
        klass = object.data.instance_val.instance->klass;
    } else if (object.type == TOAD_VAL_CLASS) {
        klass = object.data.class_val.klass;
        is_static = 1;
    } else {
        return toad_oop_call_method_checked_numeric(object_name, method_name, object_node,
                                                      argc, argv, env);
    }

    toad_value_t stack_args[8];
    int args_need_free = 0;
    toad_value_t *args =
        numeric_args_to_values_buffer(argc, argv, stack_args, 8, &args_need_free);
    if (argc > 0 && !args) return zero;
    uint64_t arg_signature = oop_method_arg_signature(argc, args);

    toad_func_t *method = NULL;
    if (cache && cache->last_class == klass && cache->is_static == is_static &&
        cache->argc == argc && cache->arg_signature == arg_signature) {
        method = cache->method;
    }
    if (!method) {
        const cmeta_type_desc *receiver_type =
            oop_admit_receiver_type(klass);
        method = toad_class_lookup_method_typed(
            klass, method_name, is_static, argc, args);
        /* Cache only after the receiver class has a valid canonical CMeta
         * identity. Cache hits remain pointer-monomorphic and perform no
         * reflection or registry lookup. */
        if (cache && receiver_type != NULL) {
            cache->last_class = klass;
            cache->method = method;
            cache->arg_signature = arg_signature;
            cache->argc = argc;
            cache->is_static = is_static;
        }
    }
    if (!method) {
        if (args_need_free) free(args);
        if (is_static) return throw_error(env, NULL, "Class has no static method '%s'", method_name);
        return throw_error(env, NULL, "Instance has no method '%s'", method_name);
    }
    if (!can_access_method(env, method, object_node)) {
        if (args_need_free) free(args);
        return throw_method_access_error(env, object_node, method_name, method);
    }

    toad_value_t result = zero;
    if (is_static) {
        result = eval_script_function(method, argc, args, env, env);
    } else {
        result = eval_instance_script_method(object.data.instance_val.instance, method, argc, args, env);
    }
    if (args_need_free) free(args);
    return result;
}

TOAD_C_API toad_value_t toad_oop_call_method_cached_numeric(
    const char *object_name, const char *method_name, toad_oop_method_cache_t *cache,
    size_t argc, const double *argv, toad_env_t *env) {
    return toad_oop_call_method_cached_checked_numeric(object_name, method_name, cache, NULL,
                                                         argc, argv, env);
}

TOAD_C_API toad_value_t toad_oop_call_bound_method(toad_value_t bound_method, size_t argc,
                                                      toad_value_t *args, toad_env_t *env) {
    toad_value_t zero = { .type = TOAD_VAL_NUMBER, .data.number = 0.0 };
    if (bound_method.type != TOAD_VAL_BOUND_METHOD || !env) return zero;

    return eval_instance_script_method(bound_method.data.bound_method_val.instance,
                                       bound_method.data.bound_method_val.method,
                                       argc, args, env);
}

TOAD_C_API toad_value_t toad_call_script_function(toad_func_t *func, size_t argc,
                                                   toad_value_t *args, toad_env_t *env) {
    toad_value_t zero = { .type = TOAD_VAL_NUMBER, .data.number = 0.0 };
    if (!func || !func->is_script || !func->data.script.body || !env) return zero;
    return eval_script_function(func, argc, args, env, env);
}

toad_value_t eval_function_value(toad_value_t function_value, size_t argc, toad_value_t *args,
                                 toad_env_t *env, const mc_ctx_t *receiver,
                                 const toad_node_t *site) {
    toad_value_t zero = { .type = TOAD_VAL_NUMBER, .data.number = 0.0 };
    if (function_value.type != TOAD_VAL_FUNCTION ||
        !function_value.data.function.body || !env) {
        return zero;
    }

    toad_func_t func;
    memset(&func, 0, sizeof(func));
    func.name = "<function>";
    func.is_script = 1;
    func.owner_class = function_value.data.function.owner_class;
    func.closure_env = function_value.data.function.closure_env;
    func.is_static_method = function_value.data.function.is_static_method;
    func.access_level = function_value.data.function.access_level;
    func.data.script.arg_params = function_value.data.function.arg_params;
    func.data.script.arg_count = function_value.data.function.arg_count;
    func.data.script.body = function_value.data.function.body;

    toad_env_t *parent_env =
        function_value.data.function.closure_env ? function_value.data.function.closure_env : env;
    return eval_call_frame(&func, argc, args, parent_env, env, NULL, receiver, site);
}

TOAD_C_API toad_value_t toad_call_function_value(toad_value_t function_value, size_t argc,
                                                 toad_value_t *args, toad_env_t *env) {
    return eval_function_value(function_value, argc, args, env, NULL, NULL);
}

TOAD_C_API toad_value_t toad_oop_get_member_checked(const char *object_name,
                                                       const char *member_name,
                                                       const toad_node_t *object_node,
                                                       toad_env_t *env) {
    toad_value_t zero = { .type = TOAD_VAL_NUMBER, .data.number = 0.0 };
    if (!object_name || !member_name || !env) return zero;

    toad_value_t object = toad_env_get(env, object_name);
    if (object.type == TOAD_VAL_INSTANCE || object.type == TOAD_VAL_CLASS) {
        toad_instance_t *self = object.type == TOAD_VAL_INSTANCE ? object.data.instance_val.instance : NULL;
        const toad_property_t *property = toad_class_property(
            self ? self->klass : object.data.class_val.klass, member_name, !self);
        if (property) return toad_read_property(property, self, env, object_node);
    }
    if (object.type == TOAD_VAL_INSTANCE) {
        if (is_private_member_name(member_name) &&
            !can_access_private_member(env, object_node)) {
            return throw_error(env, object_node, "Private member '%s' is not accessible",
                               member_name);
        }

        toad_value_t field_value;
        toad_instance_t *instance = object.data.instance_val.instance;
        if (toad_instance_get_field(instance, member_name, &field_value)) {
            toad_class_t *field_owner = NULL;
            int access = toad_class_get_instance_field_access(instance->klass, member_name,
                                                                &field_owner);
            if (!can_access_declared_field(env, field_owner, access, object_node, member_name)) {
                return throw_field_access_error(env, object_node, member_name, access);
            }
            return field_value;
        }

        toad_func_t *method = toad_instance_get_method(instance, member_name);
        if (method) {
            if (!can_access_method(env, method, object_node)) {
                return throw_method_access_error(env, object_node, member_name, method);
            }
            return toad_val_bound_method(instance, method);
        }
        return throw_error(env, NULL, "Instance has no field or method '%s'", member_name);
    }
    if (object.type == TOAD_VAL_CLASS) {
        if (is_private_member_name(member_name) &&
            !can_access_private_member(env, object_node)) {
            return throw_error(env, object_node, "Private member '%s' is not accessible",
                               member_name);
        }

        toad_value_t static_field;
        toad_class_t *klass = object.data.class_val.klass;
        if (toad_class_get_static_field(klass, member_name, &static_field)) {
            toad_class_t *field_owner = NULL;
            int access = toad_class_get_static_field_access(klass, member_name, &field_owner);
            if (!can_access_declared_field(env, field_owner, access, object_node, member_name)) {
                return throw_field_access_error(env, object_node, member_name, access);
            }
            return static_field;
        }

        toad_func_t *method = toad_class_lookup_method(klass, member_name, 1);
        if (method) {
            if (!can_access_method(env, method, object_node)) {
                return throw_method_access_error(env, object_node, member_name, method);
            }
            return eval_static_method_value(method);
        }
        return throw_error(env, NULL, "Class has no static field or method '%s'", member_name);
    }
    return zero;
}

TOAD_C_API toad_value_t toad_oop_get_member_cached_checked(
    const char *object_name, const char *member_name, toad_oop_field_cache_t *cache,
    const toad_node_t *object_node, toad_env_t *env) {
    toad_value_t zero = { .type = TOAD_VAL_NUMBER, .data.number = 0.0 };
    if (!object_name || !member_name || !env) return zero;

    toad_value_t object = toad_env_get(env, object_name);
    if (object.type == TOAD_VAL_INSTANCE || object.type == TOAD_VAL_CLASS) {
        toad_instance_t *self = object.type == TOAD_VAL_INSTANCE ? object.data.instance_val.instance : NULL;
        const toad_property_t *property = toad_class_property(
            self ? self->klass : object.data.class_val.klass, member_name, !self);
        if (property) return toad_read_property(property, self, env, object_node);
    }

    if (object.type == TOAD_VAL_INSTANCE) {
        if (is_private_member_name(member_name) &&
            !can_access_private_member(env, object_node)) {
            return throw_error(env, object_node, "Private member '%s' is not accessible",
                               member_name);
        }

        toad_instance_t *instance = object.data.instance_val.instance;
        if (cache && !cache->is_static && cache->owner == instance &&
            cache->version == instance->field_version && cache->slot) {
            if (!can_access_declared_field(env, cache->field_owner, cache->access_level,
                                           object_node, member_name)) {
                return throw_field_access_error(env, object_node, member_name,
                                                cache->access_level);
            }
            return *cache->slot;
        }

        toad_class_t *field_owner = NULL;
        int access = toad_class_get_instance_field_access(instance->klass, member_name,
                                                            &field_owner);
        toad_value_t *slot = toad_instance_get_field_slot(instance, member_name);
        if (slot) {
            if (!can_access_declared_field(env, field_owner, access, object_node, member_name)) {
                return throw_field_access_error(env, object_node, member_name, access);
            }
            if (cache) {
                cache->owner = instance;
                cache->field_owner = field_owner;
                cache->version = instance->field_version;
                cache->slot = slot;
                cache->access_level = access;
                cache->is_static = 0;
            }
            return *slot;
        }

        toad_func_t *method = toad_instance_get_method(instance, member_name);
        if (method) {
            if (!can_access_method(env, method, object_node)) {
                return throw_method_access_error(env, object_node, member_name, method);
            }
            return toad_val_bound_method(instance, method);
        }
        return throw_error(env, NULL, "Instance has no field or method '%s'", member_name);
    }

    if (object.type == TOAD_VAL_CLASS) {
        if (is_private_member_name(member_name) &&
            !can_access_private_member(env, object_node)) {
            return throw_error(env, object_node, "Private member '%s' is not accessible",
                               member_name);
        }

        toad_class_t *klass = object.data.class_val.klass;
        toad_class_t *owner = NULL;
        if (cache && cache->is_static && cache->owner) {
            toad_class_t *cached_owner = (toad_class_t *)cache->owner;
            if (cache->version == cached_owner->static_field_version && cache->slot) {
                if (!can_access_declared_field(env, cache->field_owner, cache->access_level,
                                               object_node, member_name)) {
                    return throw_field_access_error(env, object_node, member_name,
                                                    cache->access_level);
                }
                return *cache->slot;
            }
        }

        toad_value_t *slot =
            toad_class_get_static_field_slot(klass, member_name, &owner);
        if (slot) {
            int access = toad_class_get_static_field_access(klass, member_name, &owner);
            if (!can_access_declared_field(env, owner, access, object_node, member_name)) {
                return throw_field_access_error(env, object_node, member_name, access);
            }
            if (cache) {
                cache->owner = owner;
                cache->field_owner = owner;
                cache->version = owner ? owner->static_field_version : 0;
                cache->slot = slot;
                cache->access_level = access;
                cache->is_static = 1;
            }
            return *slot;
        }

        toad_func_t *method = toad_class_lookup_method(klass, member_name, 1);
        if (method) {
            if (!can_access_method(env, method, object_node)) {
                return throw_method_access_error(env, object_node, member_name, method);
            }
            return eval_static_method_value(method);
        }
        return throw_error(env, NULL, "Class has no static field or method '%s'", member_name);
    }

    return toad_oop_get_member_checked(object_name, member_name, object_node, env);
}

TOAD_C_API toad_value_t toad_oop_get_member(const char *object_name, const char *member_name,
                                               toad_env_t *env) {
    return toad_oop_get_member_checked(object_name, member_name, NULL, env);
}

TOAD_C_API toad_value_t toad_oop_set_member_checked_numeric(
    const char *object_name, const char *member_name, double value,
    const toad_node_t *object_node, toad_env_t *env) {
    return toad_oop_set_member_cached_checked_numeric(object_name, member_name, value,
                                                       NULL, object_node, env);
}

TOAD_C_API toad_value_t toad_oop_set_member_cached_checked_numeric(
    const char *object_name, const char *member_name, double value,
    toad_oop_field_cache_t *cache, const toad_node_t *object_node, toad_env_t *env) {
    toad_value_t zero = toad_val_num(0);
    if (!object_name || !member_name || !env) return zero;
    toad_value_t object = toad_env_get(env, object_name);
    toad_value_t field = toad_val_num(value);
    if (!toad_check_element(env, object_node, object_name, member_name, 0, field)) return zero;
    if (toad_value_is_object_like(&object)) {
        uint64_t revision;
        if (toad_env_select_collection(env, object_name, &revision) != 1)
            return throw_error(env, object_node, "Cannot write object '%s'", object_name);
        toad_value_t *dest = toad_env_edit_collection(env, object_name, revision);
        if (!dest || toad_map_set(dest, member_name, field) != 0)
            return throw_error(env, object_node, "Cannot store field '%s'", member_name);
        toad_note_collection_write(env, (uintptr_t)dest->data.map.htab, member_name, 0);
        return field;
    }
    if (object.type != TOAD_VAL_CLASS && object.type != TOAD_VAL_INSTANCE) return zero;
    int is_static = object.type == TOAD_VAL_CLASS;
    toad_instance_t *instance = is_static ? NULL : object.data.instance_val.instance;
    toad_class_t *klass = is_static ? object.data.class_val.klass : instance->klass;
    void *owner = is_static ? (void *)klass : (void *)instance;
    uint64_t version = is_static ? klass->static_field_version : instance->field_version;
    toad_class_t *declaring = NULL;
    int access;
    if (cache && cache->owner == owner && cache->is_static == is_static &&
        cache->version == version && cache->slot) {
        declaring = cache->field_owner;
        access = cache->access_level;
    } else {
        access = is_static ? toad_class_get_static_field_access(klass, member_name, &declaring)
                           : toad_class_get_instance_field_access(klass, member_name, &declaring);
    }
    if (!can_access_declared_field(env, declaring, access, object_node, member_name))
        return throw_field_access_error(env, object_node, member_name, access);
    if (!toad_check_class_write(declaring ? declaring : klass, member_name, instance, 1,
                                object_node, env, &field))
        return zero;
    const toad_property_t *property = toad_class_property(klass, member_name, is_static);
    if (property)
        return toad_write_property(property, instance, &field, env, object_node) ? field : zero;
    char error[256];
    int ok = is_static ? toad_class_set_static_field_checked(klass, member_name, field, error, sizeof(error))
                       : toad_instance_set_field_checked(instance, member_name, field, error, sizeof(error));
    if (!ok) return throw_error(env, object_node, "%s", error);
    if (cache) {
        cache->owner = owner;
        cache->field_owner = declaring;
        cache->version = is_static ? klass->static_field_version : instance->field_version;
        cache->slot = is_static ? toad_class_get_static_field_slot(klass, member_name, NULL)
                                : toad_instance_get_field_slot(instance, member_name);
        cache->access_level = access;
        cache->is_static = is_static;
    }
    return field;
}

TOAD_C_API toad_value_t toad_oop_set_member_numeric(const char *object_name,
                                                       const char *member_name, double value,
                                                       toad_env_t *env) {
    return toad_oop_set_member_checked_numeric(object_name, member_name, value, NULL, env);
}

TOAD_C_API toad_value_t toad_oop_instanceof_name(const char *object_name,
                                                    const char *class_name, toad_env_t *env) {
    toad_value_t zero = { .type = TOAD_VAL_NUMBER, .data.number = 0.0 };
    if (!object_name || !class_name || !env) return zero;

    toad_value_t object = toad_env_get(env, object_name);
    toad_class_t *klass = NULL;
    toad_value_t class_value = toad_env_get(env, class_name);
    if (class_value.type == TOAD_VAL_CLASS) klass = class_value.data.class_val.klass;
    if (object.type != TOAD_VAL_INSTANCE || !klass) return toad_val_num(0.0);
    return toad_val_num((double)toad_instance_of(object.data.instance_val.instance, klass));
}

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

static toad_value_t array_mutate(mc_ctx_t *mc, int push) {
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
        return array_mutate(mc, strcmp(m, "push") == 0);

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

/* The argument may run arbitrary code. Only a still-selected mutable
 * binding can be edited, and a record cannot lose a required field. */
static toad_value_t delete_map_entry(mc_ctx_t *mc, const char *key) {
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
            ? toad_val_num(toad_map_has(&mc->obj, key)) : delete_map_entry(mc, key);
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
    const datetime_t *dt;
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
        ts = datetime_to_time(dt);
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
        ts = datetime_to_time(&mc->obj.data.datetime);
        return toad_val_num((double)ts);
    }
    if (strcmp(m, "toString") == 0 || strcmp(m, "to_string") == 0 ||
        strcmp(m, "format_rfc822") == 0) {
        ts = datetime_to_time(&mc->obj.data.datetime);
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
        *out = toad_val_datetime(value.data.offset_datetime.datetime);
    else {
        toad_value_t datetime_value = toad_val_datetime(value.data.offset_datetime.datetime);
        return toad_datetime_member_get(datetime_value, member, out);
    }
    return 1;
}

toad_value_t eval_offset_datetime_method(mc_ctx_t *mc) {
    char buf[64];
    if (strcmp(mc->method, "timestamp") == 0 || strcmp(mc->method, "to_time") == 0)
        return toad_val_num((double)datetime_to_time(&mc->obj.data.offset_datetime.datetime));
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
        *out = toad_val_str(value.data.enum_val.symbol);
    else if (strcmp(member, "type") == 0)
        *out = toad_val_str(value.data.enum_val.type_name);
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
        return array_mutate(mc, strcmp(m, "push") == 0);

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

toad_value_t eval_async_method(mc_ctx_t *mc) {
    if (!vstr_eq(mc->obj.data.enum_val.type_name, vstr_from_cstr(TOAD_ASYNC_HANDLE_TYPE)))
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
    return call_promise(mc->env, mc->site, name, mc->argc + 1, args);
}

TOAD_C_API toad_value_t toad_member_call_checked_values(
    const char *object_name, const char *method_name, const toad_node_t *object_node,
    size_t argc, toad_value_t *args, toad_env_t *env) {
    toad_value_t zero = { .type = TOAD_VAL_NUMBER, .data.number = 0.0 };
    if (!object_name || !method_name || !env || (argc > 0 && !args)) return zero;

    mc_ctx_t mc = {
        .method = method_name,
        .obj = toad_env_get(env, object_name),
        .args = args,
        .argc = argc,
        .obj_node = (toad_node_t *)object_node,
        .env = env,
    };

    switch (mc.obj.type) {
        case TOAD_VAL_LIST:
        case TOAD_VAL_SET:   return eval_list_method(&mc);
        case TOAD_VAL_MAP:
        case TOAD_VAL_OBJECT: return eval_map_method(&mc);
        case TOAD_VAL_BYTES:  return eval_bytes_method(&mc);
        case TOAD_VAL_UUID:   return eval_uuid_method(&mc);
        case TOAD_VAL_DATETIME: return eval_datetime_method(&mc);
        case TOAD_VAL_DATE: return eval_date_method(&mc);
        case TOAD_VAL_TIME: return eval_time_method(&mc);
        case TOAD_VAL_DURATION: return eval_duration_method(&mc);
        case TOAD_VAL_DECIMAL: return eval_decimal_method(&mc);
        case TOAD_VAL_OFFSET_DATETIME: return eval_offset_datetime_method(&mc);
        case TOAD_VAL_TYPED_ARRAY: return eval_typed_array_method(&mc);
        case TOAD_VAL_STRING: return eval_string_method(&mc);
        case TOAD_VAL_VECTOR: return eval_vector_method(&mc);
        case TOAD_VAL_ENUM: return eval_async_method(&mc);
        case TOAD_VAL_COROUTINE: return eval_generator_method(&mc);
        case TOAD_VAL_INSTANCE:
        case TOAD_VAL_CLASS:
            return toad_oop_call_method_checked_values(object_name, method_name,
                                                         object_node, argc, args, env);
        default: {
            char full_name[256];
            int written = snprintf(full_name, sizeof(full_name), "%s.%s",
                                   object_name, method_name);
            if (written < 0 || (size_t)written >= sizeof(full_name)) {
                return throw_error(env, object_node, "Qualified function name is too long");
            }
            return toad_call_internal(full_name, argc, args, env);
        }
    }
}

TOAD_C_API toad_value_t toad_member_call_checked_numeric(
    const char *object_name, const char *method_name, const toad_node_t *object_node,
    size_t argc, const double *argv, toad_env_t *env) {
    toad_value_t zero = { .type = TOAD_VAL_NUMBER, .data.number = 0.0 };
    toad_value_t *args = numeric_args_to_values(argc, argv);
    if (argc > 0 && !args) return zero;

    toad_value_t result = toad_member_call_checked_values(
        object_name, method_name, object_node, argc, args, env);
    free(args);
    return result;
}

TOAD_C_API toad_value_t toad_member_call_checked_value_nodes(
    const char *object_name, const char *method_name, const toad_node_t *object_node,
    const toad_node_t *call_node, toad_env_t *env) {
    toad_value_t zero = { .type = TOAD_VAL_NUMBER, .data.number = 0.0 };
    if (!call_node || call_node->type != TOAD_NODE_MEMBER_CALL || !env) return zero;

    size_t actual_count = 0;
    toad_value_t *args = eval_expand_args(call_node->data.member_call.args,
                                            call_node->data.member_call.arg_count,
                                            env, &actual_count);
    if (!args && actual_count == 0) return zero;

    toad_value_t result = toad_member_call_checked_values(
        object_name, method_name, object_node, actual_count, args, env);
    free(args);
    return result;
}

int toad_env_last_line(const toad_env_t *env) {
    return env ? env->last_line : 0;
}

int toad_env_last_column(const toad_env_t *env) {
    return env ? env->last_column : 0;
}


/* ========================================================================
 * OOP - Class Registration and Lookup
 * ======================================================================== */

void toad_env_register_class(toad_env_t *env, const char *name, toad_class_t *klass) {
    if (!env || !name || !klass) return;
    toad_env_set_local(env, name, toad_val_class(klass));
    env->structure_epoch++;
}

toad_class_t *toad_env_lookup_class(toad_env_t *env, const char *name) {
    if (!env || !name) return NULL;
    toad_value_t value = toad_env_get(env, name);
    return value.type == TOAD_VAL_CLASS ? value.data.class_val.klass : NULL;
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

static int initializer_uses_receiver(const toad_node_t *node) {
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
