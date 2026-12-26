/**
 * @file var_inline.h
 * @brief Engine-private variable table layout and inline lexical-slot fast paths
 */

#ifndef TOAD_VAR_INLINE_H
#define TOAD_VAR_INLINE_H

#include "internal.h"
#include <toad/detail/grammar_gen.h>
#include <cstl.h>
#include <string.h>

#ifdef __cplusplus
#include <atomic>
#else
#include <stdatomic.h>
#endif

enum { TOAD_MAX_FREE_FRAMES = 16, TOAD_MAP_CACHE_SIZE = 16, TOAD_CALL_CACHE_SIZE = 32, TOAD_CALL_KEY_BYTES = 32 };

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

typedef struct {
    toad_var_entry_t entry;
    char name[TOAD_FRAME_NAME_BYTES];
} toad_frame_slot_t;

typedef struct {
    const char *key;
    toad_var_entry_t *entry;
    uint64_t epoch;
} toad_var_cache_slot_t;

enum { TOAD_CALL_CACHE_EMPTY = 0, TOAD_CALL_CACHE_FUNC = 1, TOAD_CALL_CACHE_BUILTIN = 2 };

typedef struct {
    uint64_t structure_epoch;
    uint64_t map_epoch;
    uint64_t registry_epoch;
    union {
        toad_func_t *func;
        toad_builtin_fn builtin;
    } target;
    uint8_t kind;
    uint8_t raw_args;
    uint8_t var_absent;
    char key[TOAD_CALL_KEY_BYTES];
} toad_call_cache_slot_t;

typedef struct toad_call_frame_s toad_call_frame_t;

typedef enum {
    TOAD_BIND_STORE,
    TOAD_BIND_CLONE,
    TOAD_BIND_BORROW,
    TOAD_BIND_MOVE
} toad_binding_mode_t;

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
    hash_map_t map;
    int block_scope;
    int module_scope;
    unsigned char marked;
    unsigned char sweeping;
    unsigned char captured; /* Sticky once any local has been promoted to a cell. */
    atomic_int has_writes; /* Keep scope flags together in every call frame. */
    uint64_t serial; /* Root allocation counter or position in its chain. */
    uint64_t map_epoch; /* Bumped on any hash_map insert/remove to invalidate cache. */
    size_t trial_refs;
    toad_env_t *pending;
    toad_value_t *object;
    toad_value_t *owner_class;
    toad_coroutine_t *generator;
    toad_write_path_t *writes; /* Non-owning, only on the capture root. */
    const toad_type_t *type_arguments;
    const toad_node_t *promise_site; /* Borrowed only during synchronous task admission. */
    toad_frame_slot_t *slots;
    size_t count;
    toad_call_frame_t *free_frames;
    unsigned free_frame_count;
    toad_var_cache_slot_t *map_cache; /* Lazily allocated only when map is used. */
    toad_call_cache_slot_t *call_cache; /* Lazily allocated only on root table. */
    void *vm_scratch; /* Lazily allocated reusable VM execution scratch on root table. */
} toad_var_table_t;

struct toad_call_frame_s {
    toad_env_t env;
    toad_var_table_t vars;
    toad_frame_slot_t slots[TOAD_FRAME_SLOTS];
};

static inline int toad_var_name_eq(const char *a, const char *b) {
    if (a[0] != b[0]) return 0;
    if (a[0] == '\0') return 1;
    if (a[1] != b[1]) return 0;
    if (a[1] == '\0') return 1;
    return strcmp(a + 2, b + 2) == 0;
}

static inline toad_var_entry_t *toad_binding_slot(toad_var_entry_t *entry) {
    return entry && entry->cell ? &entry->cell->binding : entry;
}

static inline const toad_var_entry_t *toad_binding_slot_const(const toad_var_entry_t *entry) {
    return entry && entry->cell ? &entry->cell->binding : entry;
}

static inline int toad_inline_scalar(toad_value_type_t type) {
    return type == TOAD_VAL_INTEGER || type == TOAD_VAL_NUMBER ||
           type == TOAD_VAL_BOOL || type == TOAD_VAL_NULL;
}

static inline int toad_scalar_matches_primitive_contract(const toad_type_t *contract,
                                                         toad_value_t value) {
    if (!contract) return 1;
    if (contract->kind != TOAD_TYPE_NAME || contract->children || contract->result || !contract->name)
        return 0;
    const char *n = contract->name;
    if (n[0] == 'n' && strcmp(n, "number") == 0)
        return value.type == TOAD_VAL_INTEGER || value.type == TOAD_VAL_NUMBER;
    if (n[0] == 'i' && (strcmp(n, "int64") == 0 || strcmp(n, "int") == 0 || strcmp(n, "integer") == 0))
        return value.type == TOAD_VAL_INTEGER;
    if (n[0] == 'b' && (strcmp(n, "boolean") == 0 || strcmp(n, "bool") == 0))
        return value.type == TOAD_VAL_BOOL;
    if (n[0] == 'f' && strcmp(n, "float") == 0)
        return value.type == TOAD_VAL_NUMBER;
    if ((n[0] == 'a' && strcmp(n, "any") == 0) || (n[0] == 'u' && strcmp(n, "unknown") == 0))
        return 1;
    return 0;
}

static inline toad_var_entry_t *toad_fast_find_entry(toad_env_t *env,
                                                     const toad_node_t *node,
                                                     const char *name) {
    if (!env || !env->vars) return NULL;
    uint16_t d = node->slot_depth;
    if (d == 1u) {
        toad_var_table_t *vars = (toad_var_table_t *)env->vars;
        uint16_t idx = node->slot_index;
        if (vars->slots && idx < vars->count) {
            toad_frame_slot_t *fs = &vars->slots[idx];
            if (toad_var_name_eq(fs->name, name))
                return toad_binding_slot(&fs->entry);
        }
        return NULL;
    }
    if (d > 1u) {
        toad_env_t *scope = env->parent;
        for (unsigned hops = d - 2u; hops && scope; --hops) scope = scope->parent;
        if (scope && scope->vars) {
            toad_var_table_t *vars = (toad_var_table_t *)scope->vars;
            uint16_t idx = node->slot_index;
            if (vars->slots && idx < vars->count) {
                toad_frame_slot_t *fs = &vars->slots[idx];
                if (toad_var_name_eq(fs->name, name))
                    return toad_binding_slot(&fs->entry);
            }
        }
        return NULL;
    }
    if (!env->parent) {
        toad_var_table_t *vars = (toad_var_table_t *)env->vars;
        if (vars->map_cache) {
            size_t idx = (((uintptr_t)name >> 3) ^ ((uintptr_t)name >> 11)) &
                         (TOAD_MAP_CACHE_SIZE - 1);
            toad_var_cache_slot_t *c = &vars->map_cache[idx];
            if (c->key == name && c->epoch == vars->map_epoch &&
                toad_var_name_eq(c->entry->name, name))
                return toad_binding_slot(c->entry);
        }
    } else if (!env->parent->parent && env->parent->vars) {
        toad_var_table_t *lvars = (toad_var_table_t *)env->vars;
        toad_var_table_t *rvars = (toad_var_table_t *)env->parent->vars;
        if (lvars->slots && !lvars->map.initialized && rvars->map_cache) {
            for (size_t i = 0; i < lvars->count; ++i) {
                if (toad_var_name_eq(lvars->slots[i].name, name))
                    return toad_binding_slot(&lvars->slots[i].entry);
            }
            size_t idx = (((uintptr_t)name >> 3) ^ ((uintptr_t)name >> 11)) &
                         (TOAD_MAP_CACHE_SIZE - 1);
            toad_var_cache_slot_t *c = &rvars->map_cache[idx];
            if (c->key == name && c->epoch == rvars->map_epoch &&
                toad_var_name_eq(c->entry->name, name))
                return toad_binding_slot(c->entry);
        }
    }
    return NULL;
}

static inline int toad_fast_lookup(toad_env_t *env, const toad_node_t *node,
                                   const char *name, toad_value_t *out) {
    toad_var_entry_t *entry = toad_fast_find_entry(env, node, name);
    if (entry) {
        if (entry->uninitialized) return -1;
        *out = toad_value_borrow(entry->value);
        return 1;
    }
    return toad_env_lookup(env, name, out);
}

static inline int toad_fast_assign_scalar(toad_env_t *env, const toad_node_t *node,
                                          const char *name, toad_value_t value) {
    toad_var_entry_t *slot = toad_fast_find_entry(env, node, name);
    if (slot && !slot->uninitialized && !slot->is_constant && !slot->is_borrowed &&
        toad_inline_scalar(slot->value.type) &&
        toad_scalar_matches_primitive_contract(slot->contract, value) &&
        slot->revision != UINT64_MAX) {
        slot->value = value;
        ++slot->revision;
        return 1;
    }
    return toad_env_assign_scalar(env, name, value);
}

static inline int toad_fast_update_scalar_entry(toad_var_entry_t *slot, int op,
                                                toad_value_t rhs, int postfix,
                                                toad_value_t *out) {
    if (slot->uninitialized || slot->is_constant || slot->is_borrowed ||
        slot->revision == UINT64_MAX)
        return 0;
    toad_value_t old = slot->value;
    toad_value_t next;
    if (old.type == TOAD_VAL_INTEGER && rhs.type == TOAD_VAL_INTEGER) {
        int64_t l = old.data.integer, r = rhs.data.integer;
        if (op == toad_TOKEN_PLUS) {
            if ((r > 0 && l > INT64_MAX - r) || (r < 0 && l < INT64_MIN - r)) return 0;
            next = toad_val_int(l + r);
        } else if (op == toad_TOKEN_MINUS) {
            if ((r > 0 && l < INT64_MIN + r) || (r < 0 && l > INT64_MAX + r)) return 0;
            next = toad_val_int(l - r);
        } else if (op == toad_TOKEN_MULTIPLY) {
            if (l > 0 ? (r > INT64_MAX / l || r < INT64_MIN / l)
                      : l < 0 && ((r > 0 && l < INT64_MIN / r) ||
                                  (r < 0 && l < INT64_MAX / r)))
                return 0;
            next = toad_val_int(l * r);
        } else {
            return 0;
        }
    } else if ((old.type == TOAD_VAL_NUMBER || old.type == TOAD_VAL_INTEGER) &&
               (rhs.type == TOAD_VAL_NUMBER || rhs.type == TOAD_VAL_INTEGER)) {
        double l = old.type == TOAD_VAL_NUMBER ? old.data.number : (double)old.data.integer;
        double r = rhs.type == TOAD_VAL_NUMBER ? rhs.data.number : (double)rhs.data.integer;
        if (op == toad_TOKEN_PLUS) next = toad_val_num(l + r);
        else if (op == toad_TOKEN_MINUS) next = toad_val_num(l - r);
        else if (op == toad_TOKEN_MULTIPLY) next = toad_val_num(l * r);
        else return 0;
    } else {
        return 0;
    }
    if (!toad_scalar_matches_primitive_contract(slot->contract, next)) return 0;
    slot->value = next;
    ++slot->revision;
    *out = postfix ? old : next;
    return 1;
}

static inline int toad_fast_update_scalar(toad_env_t *env, const toad_node_t *node,
                                          const char *name, int op, toad_value_t rhs,
                                          int postfix, toad_value_t *out) {
    toad_var_entry_t *slot = toad_fast_find_entry(env, node, name);
    if (slot) return toad_fast_update_scalar_entry(slot, op, rhs, postfix, out);
    return toad_env_update_scalar(env, name, op, rhs, postfix, out);
}

static inline size_t var_capacity(const toad_var_table_t *vars) {
    return vars->count + (vars->map.initialized ? hash_map_capacity(&vars->map) : 0u);
}

static inline const toad_var_entry_t *var_at(const toad_var_table_t *vars, size_t index) {
    if (index < vars->count) return &vars->slots[index].entry;
    return hash_map_value_at_const(&vars->map, index - vars->count);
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

void toad_closure_chain_acquire(void);
void toad_closure_chain_release(void);
uintptr_t toad_current_tid(void);
toad_env_t *toad_capture_root(toad_env_t *env);
int toad_grow_value_array(toad_value_t **vals, size_t *cap, size_t needed);
int toad_env_bind_local(toad_env_t *env, const char *name, toad_value_t value,
                        int is_constant, toad_binding_mode_t mode);
toad_var_entry_t *toad_env_find_binding(toad_env_t *env, const char *name,
                                        toad_env_t **owner);
int toad_env_has_local(toad_env_t *env, const char *name);
void toad_release_state_destroy(toad_release_state_t *state);
void toad_release_value(toad_value_t *value, toad_release_state_t *state);
void eval_destructure_param(toad_node_t *target, toad_value_t rhs, toad_env_t *env,
                            const toad_type_t *contract);

typedef struct {
    toad_call_frame_t frame;
    toad_env_t *caller;
    toad_env_t *parent_scope;
    toad_env_t *definition;
    const toad_node_t *body;
    const toad_type_t *returns;
    const toad_type_t *param_types[2];
    const char *param_names[2];
    size_t param_lens[2];
    size_t param_count;
    int can_borrow_params;
    int active;
} toad_seq_fast_frame_t;

int toad_seq_fast_begin(toad_seq_fast_frame_t *sf, toad_value_t callback, size_t arity,
                        toad_env_t *caller, const toad_node_t *site);
int toad_seq_fast_call(toad_seq_fast_frame_t *sf, const toad_value_t *args, toad_value_t *out);
void toad_seq_fast_end(toad_seq_fast_frame_t *sf);

#endif /* TOAD_VAR_INLINE_H */
