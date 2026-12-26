/**
 * @file vm_exec.c
 * @brief Lightweight 16-byte register bytecode micro-VM executor with flat CallInfo stack
 *
 * Uses computed-goto dispatch on Clang/GCC and standard switch dispatch on MSVC.
 * Preserves exact Toad semantics (int64 overflow fail-fast, 1e-15 div-by-zero,
 * 1e-9 float equality, null->0 arithmetic coercion, max_nodes/max_loop_iterations/
 * max_recursion, safe_point hooks, parameter/return primitive contracts, and
 * two-pass outer variable writeback on normal exit, return, or error).
 */

#include "vm_internal.h"
#include <math.h>
#include <stdio.h>
#include <string.h>

#if defined(__GNUC__) || defined(__clang__)
#define VM_LIKELY(x)   __builtin_expect(!!(x), 1)
#define VM_UNLIKELY(x) __builtin_expect(!!(x), 0)
#define VM_NOINLINE    __attribute__((noinline))
#define VM_INLINE      static inline __attribute__((always_inline))
#define VM_USE_COMPUTED_GOTO 1
#else
#define VM_LIKELY(x)   (x)
#define VM_UNLIKELY(x) (x)
#if defined(_MSC_VER)
#define VM_NOINLINE    __declspec(noinline)
#define VM_INLINE      static __forceinline
#include <intrin.h>
#else
#define VM_NOINLINE
#define VM_INLINE      static inline
#endif
#define VM_USE_COMPUTED_GOTO 0
#endif

static inline unsigned vm_ctz64(uint64_t x) {
#if defined(__GNUC__) || defined(__clang__)
    return (unsigned)__builtin_ctzll(x);
#elif defined(_MSC_VER) && defined(_M_X64)
    unsigned long idx = 0;
    _BitScanForward64(&idx, x);
    return (unsigned)idx;
#else
    unsigned n = 0;
    while ((x & 1u) == 0u) { x >>= 1; ++n; }
    return n;
#endif
}

static VM_NOINLINE void vm_slow_i64_div(int64_t l, int64_t r, toad_reg_t *dst) {
    if (VM_LIKELY(r > 0 && ((uint64_t)l | (uint64_t)r) <= UINT32_MAX)) {
        uint32_t ul = (uint32_t)l, ur = (uint32_t)r;
        uint32_t q = ul / ur;
        if (q * ur == ul) { *dst = vm_reg_int((int64_t)q); return; }
        *dst = vm_reg_num((double)l / (double)r);
        return;
    }
    if (l % r == 0) *dst = vm_reg_int(l / r);
    else *dst = vm_reg_num((double)l / (double)r);
}

static VM_NOINLINE int64_t vm_slow_i64_mod(int64_t l, int64_t r) {
    return r == -1 ? 0 : l % r;
}

VM_INLINE void vm_fast_i64_div(int64_t l, int64_t r, toad_reg_t *dst) {
    if (VM_LIKELY(r > 0 && (r & (r - 1)) == 0)) {
        int64_t mask = r - 1;
        unsigned sh = vm_ctz64((uint64_t)r);
        if ((l & mask) == 0) {
            dst->tag = TOAD_REG_INT;
            if (r == 1) { dst->u.i = l; return; }
            if (VM_LIKELY(l >= 0)) { dst->u.i = (int64_t)((uint64_t)l >> sh); return; }
            uint64_t mag = (uint64_t)0 - (uint64_t)l;
            dst->u.i = -(int64_t)(mag >> sh);
            return;
        }
        /* Exact IEEE-754 power-of-2 reciprocal: exponent = 1023 - sh (sh in 1..62). */
        uint64_t inv_bits = (uint64_t)(1023u - sh) << 52;
        double inv;
        memcpy(&inv, &inv_bits, sizeof(inv));
        dst->tag = TOAD_REG_NUM;
        dst->u.n = (double)l * inv;
        return;
    }
    vm_slow_i64_div(l, r, dst);
}

VM_INLINE int64_t vm_fast_i64_mod(int64_t l, int64_t r) {
    if (VM_LIKELY(r > 0)) {
        if (VM_LIKELY((r & (r - 1)) == 0)) {
            uint64_t mask = (uint64_t)(r - 1);
            if (VM_LIKELY(l >= 0)) return (int64_t)((uint64_t)l & mask);
            uint64_t mag = (uint64_t)0 - (uint64_t)l;
            return -(int64_t)(mag & mask);
        }
        if (VM_LIKELY(((uint64_t)l | (uint64_t)r) <= UINT32_MAX)) {
            return (int64_t)((uint32_t)l % (uint32_t)r);
        }
    }
    return vm_slow_i64_mod(l, r);
}

static int g_toad_vm_enabled = TOAD_VM_ENABLED;

void toad_vm_set_enabled(int enabled) {
    g_toad_vm_enabled = enabled != 0;
}

int toad_vm_is_enabled(void) {
    return g_toad_vm_enabled;
}

typedef struct {
    double *data;
    size_t len;
} vm_vec_view_t;

enum {
    TOAD_VM_FIELD_POOL_CAP   = 64,
    TOAD_VM_UPVAL_POOL_CAP   = 32,
    TOAD_VM_CLOSURE_POOL_CAP = 4
};

typedef struct {
    toad_var_entry_t *slot;
    const char *name;
    uint8_t prim;
} vm_upval_binding_t;

typedef struct {
    const toad_bc_chunk_t *chunk;
    toad_func_t *func;
    toad_env_t *lookup_env;
    toad_instance_t *bound_instance;
    const toad_type_t *site_type_args;
    const toad_vm_field_binding_t *fields;
    toad_instance_t *const *field_instances;
    const uint8_t *prop_getters;
    const uint8_t *prop_setters;
    const vm_upval_binding_t *upvals;
    uint8_t call_map[TOAD_VM_MAX_CALLS];
    uint8_t param_prims[TOAD_VM_MAX_PARAMS];
    const toad_type_t *param_resolved[TOAD_VM_MAX_PARAMS];
    uint8_t has_param_contracts;
    uint8_t ret_prim;
} vm_resolved_fn_t;

typedef struct {
    const uint32_t *pc;
    toad_reg_t *regs;
    size_t frame_bytes;
    uint8_t fn_id;
    uint8_t ret_dst;
} vm_call_info_t;

VM_INLINE int vm_reg_truthy(const toad_reg_t *r) {
    switch (r->tag) {
        case TOAD_REG_INT:  return r->u.i != 0;
        case TOAD_REG_NUM:  return r->u.n != 0.0 && !isnan(r->u.n);
        case TOAD_REG_BOOL: return r->u.b != 0;
        case TOAD_REG_MAP:  return toad_map_storage_count(r->u.p) > 0;
        case TOAD_REG_STR:  return r->aux > 0;
        default:            return 0;
    }
}

VM_INLINE double vm_reg_to_double(const toad_reg_t *r) {
    switch (r->tag) {
        case TOAD_REG_NUM:  return r->u.n;
        case TOAD_REG_INT:  return (double)r->u.i;
        case TOAD_REG_BOOL: return r->u.b ? 1.0 : 0.0;
        default:            return 0.0;
    }
}

VM_INLINE int vm_reg_eq_supported(const toad_reg_t *l, const toad_reg_t *r) {
    if (VM_LIKELY(l->tag < TOAD_REG_MAP && r->tag < TOAD_REG_MAP)) return 1;
    if (l->tag == TOAD_REG_NULL || r->tag == TOAD_REG_NULL) return 1;
    return l->tag == TOAD_REG_STR && r->tag == TOAD_REG_STR;
}

static VM_NOINLINE int vm_reg_eq_slow(const toad_reg_t *l, const toad_reg_t *r) {
    if (l->tag == TOAD_REG_NULL || r->tag == TOAD_REG_NULL)
        return l->tag == TOAD_REG_NULL && r->tag == TOAD_REG_NULL;
    if (l->tag == TOAD_REG_STR && r->tag == TOAD_REG_STR)
        return l->aux == r->aux && (l->aux == 0 || memcmp(l->u.p, r->u.p, l->aux) == 0);
    double dl = vm_reg_to_double(l);
    double dr = vm_reg_to_double(r);
    return fabs(dl - dr) < 1e-9;
}

VM_INLINE int vm_reg_eq(const toad_reg_t *l, const toad_reg_t *r) {
    if (VM_LIKELY(l->tag == TOAD_REG_INT && r->tag == TOAD_REG_INT))
        return l->u.i == r->u.i;
    return vm_reg_eq_slow(l, r);
}

static VM_NOINLINE int vm_reg_strict_eq(const toad_reg_t *l, const toad_reg_t *r) {
    if (l->tag == r->tag) {
        switch (l->tag) {
            case TOAD_REG_INT:  return l->u.i == r->u.i;
            case TOAD_REG_NUM:  return l->u.n == r->u.n;
            case TOAD_REG_BOOL: return (l->u.b != 0) == (r->u.b != 0);
            case TOAD_REG_NULL: return 1;
            case TOAD_REG_MAP:  return l->flags == r->flags && l->u.p == r->u.p;
            case TOAD_REG_STR:
                return l->aux == r->aux && (l->aux == 0 || memcmp(l->u.p, r->u.p, l->aux) == 0);
            default:            return 0;
        }
    }
    if (l->tag == TOAD_REG_INT && r->tag == TOAD_REG_NUM) {
        double n = r->u.n;
        return n >= -0x1p63 && n < 0x1p63 && trunc(n) == n && (int64_t)n == l->u.i;
    }
    if (l->tag == TOAD_REG_NUM && r->tag == TOAD_REG_INT) {
        double n = l->u.n;
        return n >= -0x1p63 && n < 0x1p63 && trunc(n) == n && (int64_t)n == r->u.i;
    }
    return 0;
}

static VM_NOINLINE int vm_reg_lt_slow(const toad_reg_t *l, const toad_reg_t *r) {
    return vm_reg_to_double(l) < vm_reg_to_double(r);
}

static VM_NOINLINE int vm_reg_le_slow(const toad_reg_t *l, const toad_reg_t *r) {
    return vm_reg_to_double(l) <= vm_reg_to_double(r);
}

VM_INLINE int vm_reg_lt(const toad_reg_t *l, const toad_reg_t *r) {
    if (VM_LIKELY(l->tag == TOAD_REG_INT && r->tag == TOAD_REG_INT))
        return l->u.i < r->u.i;
    if (VM_LIKELY(l->tag == TOAD_REG_NUM && r->tag == TOAD_REG_NUM))
        return l->u.n < r->u.n;
    return vm_reg_lt_slow(l, r);
}

VM_INLINE int vm_reg_le(const toad_reg_t *l, const toad_reg_t *r) {
    if (VM_LIKELY(l->tag == TOAD_REG_INT && r->tag == TOAD_REG_INT))
        return l->u.i <= r->u.i;
    if (VM_LIKELY(l->tag == TOAD_REG_NUM && r->tag == TOAD_REG_NUM))
        return l->u.n <= r->u.n;
    return vm_reg_le_slow(l, r);
}

static inline int vm_i64_add(int64_t l, int64_t r, int64_t *out) {
#if defined(__GNUC__) || defined(__clang__)
    return !__builtin_add_overflow(l, r, out);
#else
    if ((r > 0 && l > INT64_MAX - r) || (r < 0 && l < INT64_MIN - r)) return 0;
    *out = l + r;
    return 1;
#endif
}

static inline int vm_i64_sub(int64_t l, int64_t r, int64_t *out) {
#if defined(__GNUC__) || defined(__clang__)
    return !__builtin_sub_overflow(l, r, out);
#else
    if ((r > 0 && l < INT64_MIN + r) || (r < 0 && l > INT64_MAX + r)) return 0;
    *out = l - r;
    return 1;
#endif
}

static inline int vm_i64_mul(int64_t l, int64_t r, int64_t *out) {
#if defined(__GNUC__) || defined(__clang__)
    return !__builtin_mul_overflow(l, r, out);
#else
    if (l > 0 ? (r > INT64_MAX / l || r < INT64_MIN / l)
              : l < 0 && ((r > 0 && l < INT64_MIN / r) ||
                          (r < 0 && l < INT64_MAX / r)))
        return 0;
    *out = l * r;
    return 1;
#endif
}

static const toad_node_t *vm_find_site(const toad_bc_chunk_t *chunk, uint32_t pc) {
    if (!chunk) return NULL;
    size_t lo = 0, hi = chunk->site_count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        uint32_t mpc = chunk->sites[mid].pc;
        if (mpc == pc) return chunk->sites[mid].node;
        if (mpc < pc) lo = mid + 1;
        else hi = mid;
    }
    return chunk->root_node;
}

static int vm_slow_loop_tick(toad_env_t *env, uint32_t tick_nodes) {
    if (!env) return 1;
    if (env->safe_point) {
        if (env->safe_point(env->safe_point_user_data, TOAD_SAFE_POINT_LOOP, 1) != 0) {
            env->aborted = 1;
            return 0;
        }
        if (tick_nodes > 0 &&
            env->safe_point(env->safe_point_user_data, TOAD_SAFE_POINT_STEP, tick_nodes) != 0) {
            env->aborted = 1;
            return 0;
        }
        return 1;
    }
    env->aborted = 1;
    snprintf(env->error_msg, sizeof(env->error_msg), "Loop iteration limit exceeded");
    return 0;
}

static int vm_slow_call_enter(toad_env_t *env, const toad_bc_chunk_t *callee,
                              uint32_t active_depth, size_t *out_frame_bytes) {
    size_t frame_bytes = sizeof(toad_call_frame_t) +
                         (size_t)callee->param_count * sizeof(toad_value_t);
    *out_frame_bytes = frame_bytes;
    if (!env) return 1;
    if (env->safe_point) {
        if (callee->root_node && callee->root_node->line > 0) {
            env->last_line = callee->root_node->line;
            env->last_column = callee->root_node->column;
        }
        if (env->safe_point(env->safe_point_user_data,
                            TOAD_SAFE_POINT_FUNCTION_ENTER, frame_bytes) != 0) {
            env->aborted = 1;
            return 0;
        }
        if (env->curr_recursion + active_depth + 1u > env->max_recursion) {
            env->aborted = 1;
            (void)env->safe_point(env->safe_point_user_data,
                                  TOAD_SAFE_POINT_FUNCTION_LEAVE, frame_bytes);
            return 0;
        }
        if (callee->entry_nodes > 0 &&
            env->safe_point(env->safe_point_user_data,
                            TOAD_SAFE_POINT_STEP, callee->entry_nodes) != 0) {
            env->aborted = 1;
            (void)env->safe_point(env->safe_point_user_data,
                                  TOAD_SAFE_POINT_FUNCTION_LEAVE, frame_bytes);
            return 0;
        }
        return 1;
    }
    env->aborted = 1;
    return 0;
}

static void vm_unwind_safe_points(toad_env_t *env, int has_safe_point,
                                  const vm_call_info_t *call_stack,
                                  uint32_t call_depth,
                                  int entry_entered, size_t entry_frame_bytes) {
    if (!env || !has_safe_point) return;
    while (call_depth > 0) {
        --call_depth;
        (void)env->safe_point(env->safe_point_user_data,
                              TOAD_SAFE_POINT_FUNCTION_LEAVE,
                              call_stack[call_depth].frame_bytes);
    }
    if (entry_entered) {
        (void)env->safe_point(env->safe_point_user_data,
                              TOAD_SAFE_POINT_FUNCTION_LEAVE,
                              entry_frame_bytes);
    }
}

static toad_var_entry_t *vm_lookup_binding(toad_env_t *env, uint16_t depth,
                                           uint16_t index, const char *name) {
    if (!env || !env->vars) return NULL;
    if (depth == 1u) {
        toad_var_table_t *vars = (toad_var_table_t *)env->vars;
        if (vars->slots && index < vars->count) {
            toad_frame_slot_t *fs = &vars->slots[index];
            if (toad_var_name_eq(fs->name, name))
                return toad_binding_slot(&fs->entry);
        }
    } else if (depth > 1u) {
        toad_env_t *scope = env->parent;
        for (unsigned hops = depth - 2u; hops && scope; --hops) scope = scope->parent;
        if (scope && scope->vars) {
            toad_var_table_t *vars = (toad_var_table_t *)scope->vars;
            if (vars->slots && index < vars->count) {
                toad_frame_slot_t *fs = &vars->slots[index];
                if (toad_var_name_eq(fs->name, name))
                    return toad_binding_slot(&fs->entry);
            }
        }
    } else if (!env->parent) {
        toad_var_table_t *vars = (toad_var_table_t *)env->vars;
        if (vars->map_cache) {
            size_t idx = (((uintptr_t)name >> 3) ^ ((uintptr_t)name >> 11)) &
                         (TOAD_MAP_CACHE_SIZE - 1);
            toad_var_cache_slot_t *c = &vars->map_cache[idx];
            if (c->key == name && c->epoch == vars->map_epoch &&
                toad_var_name_eq(c->entry->name, name))
                return toad_binding_slot(c->entry);
        }
    }
    toad_var_entry_t *entry = toad_env_find_binding(env, name, NULL);
    return entry ? toad_binding_slot(entry) : NULL;
}

static int vm_validate_math_mask(uint32_t math_mask, toad_env_t *env) {
    if (math_mask == 0) return 1;
    for (int mid = 0; mid < TOAD_FAST_MATH_COUNT; ++mid) {
        if (!(math_mask & (1u << (unsigned)mid))) continue;
        const char *mname = toad_math_fast_name(mid);
        toad_builtin_fn expected = toad_math_fast_fn(mid);
        if (!mname || !expected ||
            toad_resolve_unshadowed_builtin(env, mname) != expected)
            return 0;
    }
    return 1;
}

static const toad_type_t *vm_resolve_type_param(const toad_type_t *t,
                                                const toad_type_t *args) {
    if (!t || t->kind != TOAD_TYPE_PARAMETER || !t->name) return t;
    for (const toad_type_t *p = args; p; p = p->next) {
        if (p->key && strcmp(p->key, t->name) == 0 &&
            !((p->qualifiers ^ t->qualifiers) & TOAD_CLASS_PARAMETER))
            return p;
    }
    return t;
}

static int vm_check_map_record(const toad_type_t *type, const void *htab,
                               toad_env_t *env, unsigned depth, unsigned *refs) {
    if (depth > 16 || *refs > 256) return -1;
    if (type->kind == TOAD_TYPE_NAME && type->result) {
        ++(*refs);
        type = type->result;
    }
    if (!type || type->kind != TOAD_TYPE_RECORD || type->result) return -1;
    for (const toad_type_t *f = type->children; f; f = f->next) {
        const toad_value_t *slot = toad_map_storage_get_ptr(htab, f->key);
        if (!slot) {
            if (!f->optional) return 0;
            continue;
        }
        const toad_type_t *ft = f;
        if (ft->kind == TOAD_TYPE_NAME && !ft->children && !ft->result && ft->name) {
            const char *n = ft->name;
            if (n[0] == 'n' && strcmp(n, "number") == 0) {
                if (slot->type != TOAD_VAL_INTEGER && slot->type != TOAD_VAL_NUMBER) return 0;
                continue;
            }
            if (n[0] == 's' && strcmp(n, "string") == 0) {
                if (slot->type != TOAD_VAL_STRING) return 0;
                continue;
            }
            if (n[0] == 'i' && (strcmp(n, "int64") == 0 || strcmp(n, "int") == 0 || strcmp(n, "integer") == 0)) {
                if (slot->type != TOAD_VAL_INTEGER) return 0;
                continue;
            }
            if (n[0] == 'b' && (strcmp(n, "boolean") == 0 || strcmp(n, "bool") == 0)) {
                if (slot->type != TOAD_VAL_BOOL) return 0;
                continue;
            }
            if ((n[0] == 'a' && strcmp(n, "any") == 0) || (n[0] == 'u' && strcmp(n, "unknown") == 0))
                continue;
            if (n[0] == 'n' && strcmp(n, "null") == 0) {
                if (slot->type != TOAD_VAL_NULL) return 0;
                continue;
            }
        }
        if ((ft->kind == TOAD_TYPE_RECORD || (ft->kind == TOAD_TYPE_NAME && ft->result)) &&
            toad_value_is_object_like(slot) && slot->data.map.htab) {
            int sub = vm_check_map_record(ft, slot->data.map.htab, env, depth + 1, refs);
            if (sub >= 0) {
                if (!sub) return 0;
                continue;
            }
        }
        if (!toad_type_accepts(ft, *slot, env)) return 0;
    }
    return 1;
}

static VM_NOINLINE int vm_check_reg_contract(const toad_type_t *contract,
                                             const toad_reg_t *r, toad_env_t *env) {
    if (!contract) return 1;
    const toad_type_t *t = contract;
    if (t->kind == TOAD_TYPE_NAME && t->result) t = t->result;
    if (t->kind == TOAD_TYPE_LITERAL) {
        if (t->name && strcmp(t->name, "string") == 0) {
            return r->tag == TOAD_REG_STR && (size_t)r->aux == t->literal.text.len &&
                   (r->aux == 0 || memcmp(r->u.p, t->literal.text.data, r->aux) == 0);
        }
        if (t->name && strcmp(t->name, "boolean") == 0)
            return r->tag == TOAD_REG_BOOL && ((r->u.b != 0) == (t->literal.integer != 0));
        if (t->name && strcmp(t->name, "number") == 0)
            return r->tag == TOAD_REG_NUM && r->u.n == t->literal.number;
        return r->tag == TOAD_REG_INT && r->u.i == t->literal.integer;
    }
    if (t->kind == TOAD_TYPE_RECORD && !t->result) {
        if (r->tag != TOAD_REG_MAP) return 0;
        unsigned refs = 0;
        int rc = vm_check_map_record(t, r->u.p, env, 1, &refs);
        if (rc >= 0) return rc;
    }
    return toad_type_accepts(contract, vm_reg_to_value(*r), env);
}

VM_INLINE int vm_reg_matches_param(const vm_resolved_fn_t *rf, uint8_t p,
                                   const toad_reg_t *r, toad_env_t *env) {
    uint8_t prim = rf->param_prims[p];
    if (VM_LIKELY(prim != VM_PRIM_CONTRACT))
        return vm_reg_tag_matches_prim(prim, r->tag);
    return vm_check_reg_contract(rf->param_resolved[p], r, env);
}

static int vm_bind_resolved_contracts(vm_resolved_fn_t *rf, toad_env_t *caller_env) {
    const toad_bc_chunk_t *ch = rf->chunk;
    if (!ch->is_generic) {
        rf->has_param_contracts = ch->has_param_contracts;
        rf->ret_prim = ch->ret_prim;
        for (uint8_t p = 0; p < ch->param_count; ++p) {
            rf->param_prims[p] = ch->param_prims[p];
            rf->param_resolved[p] = ch->param_contracts[p];
            if (ch->param_prims[p] == VM_PRIM_CONTRACT &&
                toad_type_needs_object_materialize(ch->param_contracts[p], caller_env))
                return 0;
        }
        return 1;
    }

    if (toad_env_type_arguments(rf->lookup_env) || toad_env_type_arguments(caller_env))
        return 0;

    const toad_node_t *body = ch->root_node;
    const toad_type_t *inst_args = toad_instance_arguments_for(
        rf->bound_instance, rf->func ? rf->func->owner_class : NULL);
    const toad_type_t *types = (rf->site_type_args && body && body->type_args)
                                   ? rf->site_type_args
                                   : NULL;
    if (types && (!types->key || toad_type_needs_bindings(types))) return 0;
    if (!inst_args && !types) return 0;

    mem_pool_t temp_arena;
    if (mem_init(&temp_arena, 512) != 0) return 0;

    toad_env_t temp_env = *rf->lookup_env;
    toad_var_table_t temp_vars;
    memset(&temp_vars, 0, sizeof(temp_vars));
    temp_env.parent = rf->lookup_env;
    temp_env.vars = &temp_vars;

    toad_type_t local_type;
    int borrowed_types = 0;
    if (!types) {
        temp_vars.type_arguments = inst_args;
        borrowed_types = 1;
    } else if (!types->next && !body->type_args->next) {
        local_type = *types;
        local_type.key = body->type_args->name;
        local_type.next = (toad_type_t *)inst_args;
        temp_vars.type_arguments = &local_type;
        borrowed_types = 1;
    } else {
        int match_names = !inst_args;
        if (match_names) {
            const toad_type_t *formal = body->type_args, *argument = types;
            while (formal && argument && argument->key && strcmp(formal->name, argument->key) == 0) {
                formal = formal->next;
                argument = argument->next;
            }
            match_names = (!formal && !argument);
        }
        if (match_names) {
            temp_vars.type_arguments = types;
            borrowed_types = 1;
        } else {
            toad_type_t *head = toad_copy_type_arguments(types, caller_env, &temp_arena);
            if (!head) { mem_destroy(&temp_arena); return 0; }
            toad_type_t **tail = &head;
            const toad_type_t *formal = body->type_args;
            while (*tail && formal) {
                (*tail)->key = formal->name;
                formal = formal->next;
                tail = &(*tail)->next;
            }
            if (*tail || formal) { mem_destroy(&temp_arena); return 0; }
            *tail = (toad_type_t *)inst_args;
            temp_vars.type_arguments = head;
        }
    }

    int ok = 1;
    toad_type_t view;
    rf->ret_prim = VM_PRIM_ANY;
    if (ch->ret_contract) {
        const toad_type_t *rc = toad_bind_contract(ch->ret_contract, &temp_env, &temp_arena, &view);
        rc = vm_resolve_type_param(rc, temp_vars.type_arguments);
        if (!rc) {
            ok = 0;
        } else if (rc->kind == TOAD_TYPE_NAME && !rc->children && !rc->result &&
                   rc->name && strcmp(rc->name, "void") == 0) {
            rf->ret_prim = VM_PRIM_VOID;
        } else if (!vm_classify_prim_contract(rc, &rf->ret_prim)) {
            ok = 0;
        }
    }

    rf->has_param_contracts = 0;
    for (uint8_t p = 0; ok && p < ch->param_count; ++p) {
        rf->param_prims[p] = VM_PRIM_ANY;
        rf->param_resolved[p] = NULL;
        if (ch->param_contracts[p]) {
            const toad_type_t *pc = toad_bind_contract(ch->param_contracts[p],
                                                       &temp_env, &temp_arena, &view);
            pc = vm_resolve_type_param(pc, temp_vars.type_arguments);
            if (pc && vm_classify_prim_contract(pc, &rf->param_prims[p])) {
                if (rf->param_prims[p] != VM_PRIM_ANY) rf->has_param_contracts = 1;
            } else if (borrowed_types && ch->param_contracts[p]->kind == TOAD_TYPE_PARAMETER &&
                       pc && pc != &view && !toad_type_needs_bindings(pc)) {
                const toad_type_t *stable_pc = (pc == &local_type) ? types : pc;
                if (!toad_type_needs_object_materialize(stable_pc, caller_env)) {
                    rf->param_prims[p] = VM_PRIM_CONTRACT;
                    rf->param_resolved[p] = stable_pc;
                    rf->has_param_contracts = 1;
                } else {
                    ok = 0;
                }
            } else {
                ok = 0;
            }
        }
    }

    mem_destroy(&temp_arena);
    return ok;
}

static int vm_intern_resolved(vm_resolved_fn_t *resolved, uint8_t *count,
                              const toad_bc_chunk_t *callee, toad_func_t *tf,
                              toad_env_t *lenv, toad_instance_t *callee_inst,
                              const toad_type_t *site_type_args) {
    for (uint8_t k = 0; k < *count; ++k) {
        if (resolved[k].chunk == callee && resolved[k].func == tf &&
            resolved[k].bound_instance == callee_inst &&
            resolved[k].site_type_args == site_type_args)
            return (int)k;
    }
    if (*count >= TOAD_VM_MAX_CALLS) return -1;
    uint8_t found = (*count)++;
    resolved[found].chunk = callee;
    resolved[found].func = tf;
    resolved[found].lookup_env = tf->closure_env ? tf->closure_env : lenv;
    resolved[found].bound_instance = callee_inst;
    resolved[found].site_type_args = site_type_args;
    resolved[found].fields = NULL;
    resolved[found].field_instances = NULL;
    resolved[found].prop_getters = NULL;
    resolved[found].prop_setters = NULL;
    resolved[found].upvals = NULL;
    memset(resolved[found].call_map, 0, sizeof(resolved[found].call_map));
    if (!vm_bind_resolved_contracts(&resolved[found], lenv)) {
        (*count)--;
        return -1;
    }
    return (int)found;
}

static int vm_resolve_call_graph(const toad_bc_chunk_t *root_chunk, toad_func_t *root_func,
                                 toad_instance_t *root_instance,
                                 const toad_type_t *root_site_type_args,
                                 toad_instance_t *const *objs,
                                 const uint8_t *obj_has_contract,
                                 toad_env_t *env, vm_resolved_fn_t *resolved,
                                 toad_vm_field_binding_t *field_pool,
                                 toad_instance_t **field_inst_pool,
                                 uint8_t *prop_getter_pool,
                                 uint8_t *prop_setter_pool,
                                 vm_upval_binding_t *upval_pool,
                                 toad_vm_ephemeral_chunk_t **closure_pool_ptr,
                                 toad_func_t *closure_funcs,
                                 uint8_t *out_upval_used,
                                 uint8_t *out_count) {
    resolved[0].chunk = root_chunk;
    resolved[0].func = root_func;
    resolved[0].lookup_env = (root_func && root_func->closure_env) ? root_func->closure_env : env;
    resolved[0].bound_instance = root_instance;
    resolved[0].site_type_args = root_site_type_args;
    resolved[0].fields = NULL;
    resolved[0].field_instances = NULL;
    resolved[0].prop_getters = NULL;
    resolved[0].prop_setters = NULL;
    resolved[0].upvals = NULL;
    memset(resolved[0].call_map, 0, sizeof(resolved[0].call_map));
    if (!vm_bind_resolved_contracts(&resolved[0], env)) return 0;
    uint8_t count = 1;
    uint8_t field_used = 0;
    uint8_t upval_used = 0;
    uint8_t closure_used = 0;

    for (uint8_t idx = 0; idx < count; ++idx) {
        const toad_bc_chunk_t *ch = resolved[idx].chunk;
        toad_env_t *lenv = resolved[idx].lookup_env;
        toad_class_t *cur_class = resolved[idx].func
                                      ? resolved[idx].func->owner_class
                                      : eval_current_class(env);
        if (!vm_validate_math_mask(ch->math_mask, lenv)) return 0;

        /* Bind scalar closure upvalues for function chunks that capture outer bindings. */
        if (ch->is_func && ch->num_ext > 0) {
            if ((uint32_t)upval_used + (uint32_t)ch->num_ext > TOAD_VM_UPVAL_POOL_CAP)
                return 0;
            resolved[idx].upvals = &upval_pool[upval_used];
            for (uint8_t u = 0; u < ch->num_ext; ++u) {
                const toad_vm_ext_var_t *ev = &ch->ext_vars[u];
                toad_var_entry_t *raw = toad_env_find_binding(lenv, ev->name, NULL);
                toad_var_entry_t *slot = raw ? toad_binding_slot(raw) : NULL;
                if (!slot || slot->uninitialized) return 0;
                toad_reg_t dummy;
                if (!vm_reg_from_value(slot->value, &dummy)) return 0;
                uint8_t uprim = VM_PRIM_ANY;
                if (ev->is_written) {
                    if (slot->is_constant || slot->is_borrowed) return 0;
                    if (!vm_classify_prim_contract(slot->contract, &uprim)) return 0;
                }
                upval_pool[upval_used + u].slot = slot;
                upval_pool[upval_used + u].name = ev->name;
                upval_pool[upval_used + u].prim = uprim;
            }
            upval_used = (uint8_t)(upval_used + ch->num_ext);
        }

        if (ch->num_fields > 0) {
            if ((uint32_t)field_used + (uint32_t)ch->num_fields > TOAD_VM_FIELD_POOL_CAP)
                return 0;
            resolved[idx].fields = &field_pool[field_used];
            resolved[idx].field_instances = &field_inst_pool[field_used];
            resolved[idx].prop_getters = &prop_getter_pool[field_used];
            resolved[idx].prop_setters = &prop_setter_pool[field_used];
            for (uint8_t f = 0; f < ch->num_fields; ++f) {
                const toad_vm_field_site_t *fs = &ch->field_sites[f];
                toad_instance_t *target_inst = (fs->obj_idx == TOAD_VM_OBJ_THIS)
                                                   ? resolved[idx].bound_instance
                                                   : objs[fs->obj_idx];
                if (!target_inst) return 0;
                uint8_t pidx = (uint8_t)(field_used + f);
                prop_getter_pool[pidx] = 0xFF;
                prop_setter_pool[pidx] = 0xFF;
                if (!toad_instance_bind_vm_scalar_field(target_inst, fs->member, cur_class,
                                                        fs->receiver_node, fs->is_written,
                                                        &field_pool[pidx])) {
                    if (env->exec_script_body) return 0;
                    if (fs->obj_idx != TOAD_VM_OBJ_THIS && obj_has_contract &&
                        obj_has_contract[fs->obj_idx])
                        return 0;
                    toad_func_t *gfn = NULL;
                    toad_func_t *sfn = NULL;
                    if (!toad_instance_bind_vm_property(target_inst, fs->member, cur_class,
                                                        fs->receiver_node,
                                                        fs->is_read, fs->is_written,
                                                        &gfn, &sfn))
                        return 0;
                    memset(&field_pool[pidx], 0, sizeof(field_pool[pidx]));
                    if (gfn) {
                        if (!gfn->data.script.body ||
                            gfn->data.script.body->type != TOAD_NODE_BLOCK)
                            return 0;
                        const toad_bc_chunk_t *gch = gfn->data.script.body->data.block.bytecode;
                        if (!gch || !gch->is_func || !gch->is_method || gch->param_count != 0 ||
                            gch->num_ext != 0 || gch->num_vecs != 0 || gch->num_objs != 0)
                            return 0;
                        int gid = vm_intern_resolved(resolved, &count, gch, gfn, lenv, target_inst, NULL);
                        if (gid < 0) return 0;
                        prop_getter_pool[pidx] = (uint8_t)gid;
                    }
                    if (sfn) {
                        if (!sfn->data.script.body ||
                            sfn->data.script.body->type != TOAD_NODE_BLOCK)
                            return 0;
                        const toad_bc_chunk_t *sch = sfn->data.script.body->data.block.bytecode;
                        if (!sch || !sch->is_func || !sch->is_method || sch->param_count != 1 ||
                            sch->num_ext != 0 || sch->num_vecs != 0 || sch->num_objs != 0)
                            return 0;
                        int sid = vm_intern_resolved(resolved, &count, sch, sfn, lenv, target_inst, NULL);
                        if (sid < 0) return 0;
                        prop_setter_pool[pidx] = (uint8_t)sid;
                    }
                }
                field_inst_pool[pidx] = target_inst;
            }
            field_used = (uint8_t)(field_used + ch->num_fields);
        }

        if (ch->num_calls > 0 && env->exec_script_body) return 0;
        for (uint8_t s = 0; s < ch->num_calls; ++s) {
            const toad_vm_call_site_t *cs = &ch->call_sites[s];
            toad_func_t *tf = NULL;
            const toad_bc_chunk_t *callee = NULL;
            toad_instance_t *callee_inst = NULL;

            if (cs->kind == VM_CALL_FREE) {
                toad_var_entry_t *binding = toad_env_find_binding(lenv, cs->name, NULL);
                if (binding) {
                    toad_var_entry_t *bslot = toad_binding_slot(binding);
                    if (!bslot || bslot->uninitialized ||
                        bslot->value.type != TOAD_VAL_FUNCTION ||
                        (bslot->value.flags & TOAD_FUNC_FLAG_PROMISE_SETTLER) ||
                        bslot->value.data.function.owner_class != NULL ||
                        toad_func_arg_count(bslot->value) != cs->argc ||
                        !bslot->value.data.function.body)
                        return 0;
                    const toad_node_t *cbody = bslot->value.data.function.body;
                    toad_env_t *cenv = bslot->value.data.function.closure_env;
                    int ci = -1;
                    for (uint8_t j = 0; j < closure_used; ++j) {
                        if (closure_funcs[j].data.script.body == cbody &&
                            closure_funcs[j].closure_env == cenv) {
                            ci = (int)j;
                            break;
                        }
                    }
                    if (ci < 0) {
                        if (closure_used >= TOAD_VM_CLOSURE_POOL_CAP) return 0;
                        if (!*closure_pool_ptr) {
                            *closure_pool_ptr = (toad_vm_ephemeral_chunk_t *)malloc(
                                TOAD_VM_CLOSURE_POOL_CAP * sizeof(toad_vm_ephemeral_chunk_t));
                            if (!*closure_pool_ptr) return 0;
                        }
                        ci = (int)closure_used;
                        if (!toad_vm_compile_ephemeral_func(
                                &(*closure_pool_ptr)[ci], cbody,
                                bslot->value.data.function.arg_params, cs->argc, 1))
                            return 0;
                        memset(&closure_funcs[ci], 0, sizeof(closure_funcs[ci]));
                        closure_funcs[ci].name = (char *)cs->name;
                        closure_funcs[ci].is_script = 1;
                        closure_funcs[ci].closure_env = cenv;
                        closure_funcs[ci].data.script.arg_params =
                            bslot->value.data.function.arg_params;
                        closure_funcs[ci].data.script.arg_count = cs->argc;
                        closure_funcs[ci].data.script.body = (toad_node_t *)cbody;
                        closure_used++;
                    }
                    tf = &closure_funcs[ci];
                    callee = &(*closure_pool_ptr)[ci].chunk;
                } else {
                    tf = toad_registered_function(lenv, cs->name, 1);
                    if (!tf || !tf->is_script || tf->owner_class ||
                        !tf->data.script.body || tf->data.script.body->type != TOAD_NODE_BLOCK)
                        return 0;
                    callee = tf->data.script.body->data.block.bytecode;
                    if (!callee || !callee->is_func || callee->is_method ||
                        callee->param_count != cs->argc ||
                        callee->num_ext != 0 || callee->num_vecs != 0 || callee->num_objs != 0)
                        return 0;
                }
            } else if (cs->kind == VM_CALL_METHOD) {
                callee_inst = (cs->obj_idx == TOAD_VM_OBJ_THIS)
                                  ? resolved[idx].bound_instance
                                  : objs[cs->obj_idx];
                if (!callee_inst || !callee_inst->klass) return 0;
                tf = toad_class_resolve_vm_method(callee_inst->klass, callee_inst, cs->name,
                                                  cs->argc, cur_class, cs->receiver_node);
                if (!tf || !tf->data.script.body || tf->data.script.body->type != TOAD_NODE_BLOCK)
                    return 0;
                callee = tf->data.script.body->data.block.bytecode;
                if (!callee || !callee->is_func || !callee->is_method ||
                    callee->param_count != cs->argc ||
                    callee->num_ext != 0 || callee->num_vecs != 0 || callee->num_objs != 0)
                    return 0;
            } else if (cs->kind == VM_CALL_SUPER) {
                callee_inst = resolved[idx].bound_instance;
                toad_class_t *owner = resolved[idx].func ? resolved[idx].func->owner_class : NULL;
                if (!callee_inst || !owner || !owner->prototype) return 0;
                tf = toad_class_resolve_vm_method(owner->prototype, NULL, cs->name,
                                                  cs->argc, owner, cs->receiver_node);
                if (!tf || !tf->data.script.body || tf->data.script.body->type != TOAD_NODE_BLOCK)
                    return 0;
                callee = tf->data.script.body->data.block.bytecode;
                if (!callee || !callee->is_func || !callee->is_method ||
                    callee->param_count != cs->argc ||
                    callee->num_ext != 0 || callee->num_vecs != 0 || callee->num_objs != 0)
                    return 0;
            } else {
                return 0;
            }

            const toad_type_t *site_ta = cs->site ? cs->site->type_args : NULL;
            uint8_t sret = VM_PRIM_ANY;
            uint8_t sp_prims[TOAD_VM_MAX_PARAMS];
            int has_site_sig = 0;
            if (cs->site && cs->site->annotation) {
                const toad_type_t *sig = cs->site->annotation;
                if (toad_ambient_signature(sig) || toad_is_guard(sig->result)) return 0;
                if (sig->result && sig->result->kind == TOAD_TYPE_NAME &&
                    !sig->result->children && !sig->result->result &&
                    sig->result->name && strcmp(sig->result->name, "void") == 0) {
                    sret = VM_PRIM_VOID;
                } else if (!vm_classify_prim_contract(sig->result, &sret)) {
                    return 0;
                }
                const toad_type_t *sp = sig->children;
                for (uint8_t p = 0; p < cs->argc; ++p) {
                    if (!sp || !vm_classify_prim_contract(sp, &sp_prims[p])) return 0;
                    sp = sp->next;
                }
                has_site_sig = 1;
            }
            int found = vm_intern_resolved(resolved, &count, callee, tf, lenv, callee_inst, site_ta);
            if (found < 0) return 0;
            if (has_site_sig) {
                if (sret != VM_PRIM_ANY && resolved[found].ret_prim != sret) return 0;
                for (uint8_t p = 0; p < cs->argc; ++p) {
                    if (sp_prims[p] != VM_PRIM_ANY && resolved[found].param_prims[p] != sp_prims[p])
                        return 0;
                }
            }
            resolved[idx].call_map[s] = (uint8_t)found;
        }
    }
    *out_upval_used = upval_used;
    *out_count = count;
    return 1;
}

static void vm_writeback_ext(const toad_bc_chunk_t *chunk, toad_env_t *env,
                             toad_var_entry_t **ext_slots,
                             const toad_reg_t *init_vals,
                             const toad_reg_t *regs) {
    if (!chunk || chunk->is_func || chunk->num_ext == 0) return;
    /* Pass 1: update all existing slots BEFORE any new binding insertion can
     * rehash env->vars->map and invalidate cached toad_var_entry_t pointers. */
    for (uint8_t k = 0; k < chunk->num_ext; ++k) {
        if (!chunk->ext_vars[k].is_written) continue;
        toad_var_entry_t *slot = ext_slots[k];
        if (!slot) continue;
        toad_reg_t val = regs[chunk->ext_vars[k].reg];
        if (val.tag == TOAD_REG_UNSET) continue;
        if (val.tag != init_vals[k].tag || val.u.i != init_vals[k].u.i) {
            if (val.tag >= TOAD_REG_MAP) {
                toad_env_assign(env, chunk->ext_vars[k].name, vm_reg_to_value(val));
            } else {
                slot->value = vm_reg_to_value(val);
                if (slot->revision != UINT64_MAX) ++slot->revision;
            }
        }
    }
    /* Pass 2: create any newly assigned outer bindings after Pass 1 completes. */
    for (uint8_t k = 0; k < chunk->num_ext; ++k) {
        if (!chunk->ext_vars[k].is_written || ext_slots[k]) continue;
        toad_reg_t val = regs[chunk->ext_vars[k].reg];
        if (val.tag == TOAD_REG_UNSET) continue;
        toad_env_assign(env, chunk->ext_vars[k].name, vm_reg_to_value(val));
    }
}

static inline void vm_sync_budgets(toad_env_t *env, int has_safe_point,
                                   uint32_t loops_rem, uint32_t nodes_rem) {
    if (!env || has_safe_point) return;
    env->curr_loop_iterations = env->max_loop_iterations - loops_rem;
    env->curr_nodes = env->max_nodes - nodes_rem;
}

VM_INLINE void vm_write_scalar_value(toad_value_t *dst, const toad_reg_t *r) {
    switch (r->tag) {
        case TOAD_REG_INT:  dst->type = TOAD_VAL_INTEGER; dst->data.integer = r->u.i; break;
        case TOAD_REG_NUM:  dst->type = TOAD_VAL_NUMBER;  dst->data.number  = r->u.n; break;
        case TOAD_REG_BOOL: dst->type = TOAD_VAL_BOOL;    dst->data.boolean = r->u.b != 0; break;
        default:            dst->type = TOAD_VAL_NULL;    break;
    }
}

static inline double vm_eval_math1(int mid, double x) {
    switch (mid) {
        case TOAD_FAST_MATH_SIN:   return sin(x);
        case TOAD_FAST_MATH_COS:   return cos(x);
        case TOAD_FAST_MATH_TAN:   return tan(x);
        case TOAD_FAST_MATH_SQRT:  return sqrt(x);
        case TOAD_FAST_MATH_ABS:   return fabs(x);
        case TOAD_FAST_MATH_EXP:   return exp(x);
        case TOAD_FAST_MATH_LOG:   return log(x);
        case TOAD_FAST_MATH_CEIL:  return ceil(x);
        case TOAD_FAST_MATH_FLOOR: return floor(x);
        case TOAD_FAST_MATH_ROUND: return round(x);
        default:                   return 0.0;
    }
}

typedef struct {
    toad_sequence_op_t op;
    const double *src_data;
    const toad_reg_t *src_regs;
    size_t count;
    size_t step;
    size_t cur_i;
    toad_value_t vec_out;
    double *dst_data;
    size_t dst_len;
    toad_reg_t acc;
    const toad_type_t *contract;
    const toad_node_t *site;
    const toad_node_t *sort_obj_node;
    size_t *sort_indices;
    size_t *sort_next;
    size_t sort_width;
    size_t sort_base;
    size_t sort_mid;
    size_t sort_end;
    size_t sort_a;
    size_t sort_b;
    size_t sort_i;
    uint8_t out_prim;
    uint8_t is_reduce;
    uint8_t backwards;
    uint8_t has_vec_out;
    uint8_t pack_int;
    uint8_t is_sort;
} vm_seq_batch_t;

typedef struct {
    int is_vec;
    int exhausted;
    toad_coroutine_t *gen;
    toad_vm_coro_state_t *vcoro;
    const toad_type_t *gcontract;
    int fast_gen;
    const double *vec_data;
    size_t vec_len;
    size_t vec_idx;
} vm_for_of_state_t;

static int vm_coro_step_core(toad_vm_coro_state_t *coro, toad_generator_action_t action,
                             toad_value_t input, const toad_type_t *contract,
                             toad_env_t *caller, toad_value_t *out,
                             toad_reg_t *out_reg, uint32_t *io_loops_rem,
                             uint32_t *io_nodes_rem);

/* Shared execution core for compiled loops (entry_is_func == 0), direct
 * function/method invocations (entry_is_func == 1, seq == NULL), and batch
 * vector sequence callbacks (entry_is_func == 1, seq != NULL). */
static VM_NOINLINE int vm_slow_call_fallback(
    const vm_resolved_fn_t *callee_rf, uint8_t argc, const toad_reg_t *arg_regs,
    const toad_node_t *call_site, uint32_t call_depth, int entry_is_func,
    int has_safe_point, uint32_t *loops_rem, uint32_t *nodes_rem,
    int need_result, toad_env_t *env, toad_reg_t *out_reg, const char **err_msg) {
    toad_value_t slow_args[TOAD_VM_MAX_PARAMS];
    for (uint8_t p = 0; p < argc; ++p)
        slow_args[p] = vm_reg_to_value(arg_regs[p]);
    uint32_t saved_rec = env->curr_recursion;
    env->curr_recursion = saved_rec + call_depth + (uint32_t)entry_is_func;
    vm_sync_budgets(env, has_safe_point, *loops_rem, *nodes_rem);
    toad_value_t rval = eval_call_frame(
        callee_rf->func, argc, argc ? slow_args : NULL,
        callee_rf->func->closure_env ? callee_rf->func->closure_env : env,
        env, callee_rf->bound_instance, NULL, call_site);
    env->curr_recursion = saved_rec;
    if (!has_safe_point) {
        *loops_rem = env->curr_loop_iterations <= env->max_loop_iterations
                         ? env->max_loop_iterations - env->curr_loop_iterations : 0u;
        *nodes_rem = env->curr_nodes <= env->max_nodes
                         ? env->max_nodes - env->curr_nodes : 0u;
    }
    if (env->aborted || env->flow != toad_FLOW_NORMAL) {
        toad_value_destroy(&rval);
        return -1; /* fail_aborted */
    }
    if (need_result) {
        if (!vm_reg_from_value(rval, out_reg)) {
            toad_value_destroy(&rval);
            *err_msg = "Type error: unexpected non-scalar return value";
            return -2; /* fail_error */
        }
    } else {
        toad_value_destroy(&rval);
    }
    return 1;
}

static VM_NOINLINE void vm_report_setfield_error(
    toad_instance_t *target_inst, const char *fname, toad_reg_t val,
    const toad_node_t *site, toad_env_t *env) {
    char err_buf[256];
    err_buf[0] = '\0';
    (void)toad_instance_set_field_checked(target_inst, fname,
                                          vm_reg_to_value(val),
                                          err_buf, sizeof(err_buf));
    throw_error(env, site, "%s", err_buf[0] ? err_buf : "Invalid field value");
}

static VM_NOINLINE void vm_report_call_param_error(
    const vm_resolved_fn_t *callee_rf, uint8_t argc, const toad_reg_t *arg_regs,
    uint8_t bad_idx, const toad_node_t *call_site, toad_env_t *env) {
    const toad_bc_chunk_t *callee = callee_rf->chunk;
    if (callee->is_generic) {
        toad_value_t slow_args[TOAD_VM_MAX_PARAMS];
        for (uint8_t q = 0; q < argc; ++q)
            slow_args[q] = vm_reg_to_value(arg_regs[q]);
        toad_value_t rval = eval_call_frame(
            callee_rf->func, argc, argc ? slow_args : NULL,
            callee_rf->func->closure_env ? callee_rf->func->closure_env : env,
            env, callee_rf->bound_instance, NULL, call_site);
        toad_value_destroy(&rval);
    } else if (callee->param_contracts[bad_idx]) {
        toad_check_value(callee->param_contracts[bad_idx],
                         vm_reg_to_value(arg_regs[bad_idx]),
                         env, callee->param_sites[bad_idx], "Parameter");
    } else {
        throw_error(env, callee->param_sites[bad_idx], "Type error for parameter");
    }
}

typedef struct {
    toad_reg_t reg_stack[TOAD_VM_STACK_REGS];
    vm_call_info_t call_stack[TOAD_VM_MAX_CALL_DEPTH];
    vm_resolved_fn_t resolved[TOAD_VM_MAX_CALLS];
    toad_vm_field_binding_t field_pool[TOAD_VM_FIELD_POOL_CAP];
    toad_instance_t *field_inst_pool[TOAD_VM_FIELD_POOL_CAP];
    uint8_t prop_getter_pool[TOAD_VM_FIELD_POOL_CAP];
    uint8_t prop_setter_pool[TOAD_VM_FIELD_POOL_CAP];
    vm_upval_binding_t upval_pool[TOAD_VM_UPVAL_POOL_CAP];
    toad_func_t closure_funcs[TOAD_VM_CLOSURE_POOL_CAP];
    toad_var_entry_t *ext_slots[TOAD_VM_MAX_EXT_VARS];
    toad_reg_t init_vals[TOAD_VM_MAX_EXT_VARS];
    uint8_t ext_prim[TOAD_VM_MAX_EXT_VARS];
    toad_instance_t *objs[TOAD_VM_MAX_OBJS];
    uint8_t obj_has_contract[TOAD_VM_MAX_OBJS];
    vm_vec_view_t vecs[TOAD_VM_MAX_VECS];
    uint8_t in_use;
} vm_exec_scratch_t;

static int vm_run_engine_inner(const toad_bc_chunk_t *root_chunk, toad_func_t *root_func,
                               toad_instance_t *root_instance,
                               const toad_type_t *root_site_type_args,
                               int entry_is_func, size_t entry_argc, const toad_value_t *entry_args,
                               vm_seq_batch_t *seq, vm_for_of_state_t *for_of,
                               vm_exec_scratch_t *sc,
                               toad_vm_ephemeral_chunk_t **closure_pool_out,
                               toad_env_t *env, toad_value_t *out) {
    /* 0. Hoist outer OOP instance variables (loop chunks only) before call graph binding. */
    toad_instance_t **objs = sc->objs;
    uint8_t *obj_has_contract = sc->obj_has_contract;
    if (root_chunk->num_objs > 0) {
        toad_env_t *cap_root = toad_capture_root(env);
        const toad_var_table_t *root_vars = cap_root ? (const toad_var_table_t *)cap_root->vars : NULL;
        for (uint8_t o = 0; o < root_chunk->num_objs; ++o) {
            const toad_vm_obj_var_t *ov = &root_chunk->obj_vars[o];
            toad_var_entry_t *slot = vm_lookup_binding(env, ov->slot_depth, ov->slot_index, ov->name);
            if (!slot || slot->uninitialized || slot->value.type != TOAD_VAL_INSTANCE ||
                !slot->value.data.instance_val.instance)
                return 0;
            toad_instance_t *inst = slot->value.data.instance_val.instance;
            obj_has_contract[o] = (uint8_t)(slot->contract != NULL);
            if (ov->is_written) {
                if (root_vars && root_vars->writes) return 0;
                if (slot->contract) {
                    const toad_type_t *ct = slot->contract;
                    if (ct->kind != TOAD_TYPE_NAME || ct->qualifiers || ct->children ||
                        !ct->name || !inst->klass || !inst->klass->name ||
                        strcmp(ct->name, inst->klass->name) != 0)
                        return 0;
                }
            }
            objs[o] = inst;
        }
    }

    vm_resolved_fn_t *resolved = sc->resolved;
    toad_vm_field_binding_t *field_pool = sc->field_pool;
    toad_instance_t **field_inst_pool = sc->field_inst_pool;
    uint8_t *prop_getter_pool = sc->prop_getter_pool;
    uint8_t *prop_setter_pool = sc->prop_setter_pool;
    vm_upval_binding_t *upval_pool = sc->upval_pool;
    toad_func_t *closure_funcs = sc->closure_funcs;
    uint8_t upval_used = 0;
    uint8_t resolved_count = 0;
    if (!vm_resolve_call_graph(root_chunk, root_func, root_instance, root_site_type_args,
                               objs, obj_has_contract, env,
                               resolved, field_pool, field_inst_pool,
                               prop_getter_pool, prop_setter_pool, upval_pool,
                               closure_pool_out, closure_funcs, &upval_used, &resolved_count))
        return 0;

    /* 1. Validate & hoist vector bindings (loop chunks only). */
    vm_vec_view_t *vecs = sc->vecs;
    if (root_chunk->num_vecs > 0) {
        toad_env_t *cap_root = toad_capture_root(env);
        const toad_var_table_t *root_vars = cap_root ? (const toad_var_table_t *)cap_root->vars : NULL;
        if (root_vars && root_vars->writes) return 0;

        for (uint8_t v = 0; v < root_chunk->num_vecs; ++v) {
            const toad_vm_vec_var_t *vv = &root_chunk->vec_vars[v];
            toad_var_entry_t *slot = vm_lookup_binding(env, vv->slot_depth, vv->slot_index, vv->name);
            if (!slot || slot->uninitialized || slot->value.type != TOAD_VAL_VECTOR)
                return 0;
            if (vv->is_written) {
                if (slot->is_constant || slot->contract || slot->is_borrowed ||
                    !slot->value.storage || mem_buffer_ref_count(slot->value.storage) > 1)
                    return 0;
            } else if (slot->contract && slot->contract->kind == TOAD_TYPE_TUPLE) {
                return 0;
            }
            vecs[v].data = slot->value.data.vector.data;
            vecs[v].len = slot->value.data.vector.size;
        }
    }

    /* 2. Prepare flat register stack and hoist outer scalar bindings or function args. */
    toad_reg_t *const reg_stack = sc->reg_stack;
    toad_var_entry_t **ext_slots = sc->ext_slots;
    toad_reg_t *init_vals = sc->init_vals;
    uint8_t *ext_prim = sc->ext_prim;

    if (entry_is_func) {
        if (entry_argc != root_chunk->param_count) return 0;
        for (size_t i = 0; i < entry_argc; ++i) {
            toad_reg_t rv;
            if (!vm_reg_from_value_ro(&entry_args[i], &rv)) return 0;
            if (resolved[0].has_param_contracts &&
                !vm_reg_matches_param(&resolved[0], (uint8_t)i, &rv, env))
                return 0;
            reg_stack[i] = rv;
        }
    } else {
        for (uint8_t k = 0; k < root_chunk->num_ext; ++k) {
            const toad_vm_ext_var_t *ev = &root_chunk->ext_vars[k];
            toad_var_entry_t *slot = vm_lookup_binding(env, ev->slot_depth, ev->slot_index, ev->name);
            ext_slots[k] = slot;
            ext_prim[k] = VM_PRIM_ANY;

            if (slot) {
                if (slot->uninitialized) return 0;
                toad_reg_t reg_val;
                if (ev->is_written) {
                    if (!vm_reg_from_value(slot->value, &reg_val)) return 0;
                    if (slot->is_constant || slot->is_borrowed) return 0;
                    uint8_t prim = VM_PRIM_ANY;
                    if (!vm_classify_prim_contract(slot->contract, &prim)) return 0;
                    if (prim != VM_PRIM_ANY && prim != VM_PRIM_NUMBER) return 0;
                    ext_prim[k] = prim;
                } else {
                    if (!vm_reg_from_value_ro(&slot->value, &reg_val)) return 0;
                }
                reg_stack[ev->reg] = reg_val;
                init_vals[k] = reg_val;
            } else {
                if (ev->is_read && !ev->is_written) return 0;
                toad_reg_t unset = { .tag = TOAD_REG_UNSET };
                reg_stack[ev->reg] = unset;
                init_vals[k] = unset;
            }
        }
        /* Reject if any live closure upvalue aliases a register-promoted loop ext_var. */
        if (upval_used > 0 && root_chunk->num_ext > 0) {
            for (uint8_t u = 0; u < upval_used; ++u) {
                for (uint8_t k = 0; k < root_chunk->num_ext; ++k) {
                    if (ext_slots[k] && ext_slots[k] == upval_pool[u].slot)
                        return 0;
                }
            }
        }
    }

    /* 3. Initialize safety budgets in local registers. */
    int has_safe_point = env->safe_point != NULL;
    uint32_t loops_rem = 0;
    uint32_t nodes_rem = 0;
    uint32_t recursion_rem = 0;
    int entry_entered = 0;
    size_t entry_frame_bytes = 0;
    uint32_t init_cost = entry_is_func ? (uint32_t)root_chunk->entry_nodes : root_chunk->init_nodes;

    if (entry_is_func) {
        entry_frame_bytes = sizeof(toad_call_frame_t) + entry_argc * sizeof(toad_value_t);
        if (has_safe_point) {
            if (root_chunk->root_node && root_chunk->root_node->line > 0) {
                env->last_line = root_chunk->root_node->line;
                env->last_column = root_chunk->root_node->column;
            }
            if (env->safe_point(env->safe_point_user_data,
                                TOAD_SAFE_POINT_FUNCTION_ENTER, entry_frame_bytes) != 0) {
                env->aborted = 1;
                *out = toad_val_num(0.0);
                return 1;
            }
            entry_entered = 1;
        }
        if (env->curr_recursion >= env->max_recursion) {
            env->aborted = 1;
            if (entry_entered)
                (void)env->safe_point(env->safe_point_user_data,
                                      TOAD_SAFE_POINT_FUNCTION_LEAVE, entry_frame_bytes);
            *out = toad_val_num(0.0);
            return 1;
        }
        if (has_safe_point) {
            if (init_cost > 0 &&
                env->safe_point(env->safe_point_user_data, TOAD_SAFE_POINT_STEP, init_cost) != 0) {
                env->aborted = 1;
                (void)env->safe_point(env->safe_point_user_data,
                                      TOAD_SAFE_POINT_FUNCTION_LEAVE, entry_frame_bytes);
                *out = toad_val_num(0.0);
                return 1;
            }
        } else {
            recursion_rem = env->max_recursion - (env->curr_recursion + 1u);
            loops_rem = env->curr_loop_iterations <= env->max_loop_iterations
                            ? env->max_loop_iterations - env->curr_loop_iterations
                            : 0u;
            nodes_rem = env->curr_nodes <= env->max_nodes
                            ? env->max_nodes - env->curr_nodes
                            : 0u;
            if (nodes_rem < init_cost) {
                env->curr_nodes = env->max_nodes;
                env->aborted = 1;
                snprintf(env->error_msg, sizeof(env->error_msg), "Node limit exceeded");
                if (seq && seq->has_vec_out) toad_value_destroy(&seq->vec_out);
                *out = toad_val_num(0.0);
                return 1;
            }
            nodes_rem -= init_cost;
            if (seq) {
                if (loops_rem == 0) {
                    env->aborted = 1;
                    snprintf(env->error_msg, sizeof(env->error_msg), "Loop iteration limit exceeded");
                    if (seq->has_vec_out) toad_value_destroy(&seq->vec_out);
                    *out = toad_val_num(0.0);
                    return 1;
                }
                --loops_rem;
            }
        }
    } else {
        if (has_safe_point) {
            if (init_cost > 0 &&
                env->safe_point(env->safe_point_user_data, TOAD_SAFE_POINT_STEP, init_cost) != 0) {
                env->aborted = 1;
                *out = toad_val_num(0.0);
                return 1;
            }
        } else {
            recursion_rem = env->curr_recursion <= env->max_recursion
                                ? env->max_recursion - env->curr_recursion
                                : 0u;
            loops_rem = env->curr_loop_iterations <= env->max_loop_iterations
                            ? env->max_loop_iterations - env->curr_loop_iterations
                            : 0u;
            nodes_rem = env->curr_nodes <= env->max_nodes
                            ? env->max_nodes - env->curr_nodes
                            : 0u;
            if (nodes_rem < init_cost) {
                env->curr_nodes = env->max_nodes;
                env->aborted = 1;
                snprintf(env->error_msg, sizeof(env->error_msg), "Node limit exceeded");
                if (seq && seq->has_vec_out) toad_value_destroy(&seq->vec_out);
                *out = toad_val_num(0.0);
                return 1;
            }
            nodes_rem -= init_cost;
            if (seq) {
                if (loops_rem == 0) {
                    env->aborted = 1;
                    snprintf(env->error_msg, sizeof(env->error_msg), "Loop iteration limit exceeded");
                    if (seq->has_vec_out) toad_value_destroy(&seq->vec_out);
                    *out = toad_val_num(0.0);
                    return 1;
                }
                --loops_rem;
            }
        }
    }

    vm_call_info_t *const call_stack = sc->call_stack;
    uint32_t call_depth = 0;

    uint8_t cur_fn_id = 0;
    const vm_resolved_fn_t *cur_fn = &resolved[0];
    const toad_bc_chunk_t *cur_chunk = root_chunk;
    toad_reg_t *regs = reg_stack;
    toad_reg_t *const reg_stack_end = reg_stack + TOAD_VM_STACK_REGS;
    const toad_reg_t *consts = cur_chunk->consts;
    const toad_vm_field_binding_t *fields = cur_fn->fields;
    const uint32_t *pc = cur_chunk->code;
    uint32_t ins;

#if VM_USE_COMPUTED_GOTO
    static const void *const dispatch_table[VM_OP_COUNT] = {
        [VM_OP_LOADK]          = &&op_LOADK,
        [VM_OP_LOADI]          = &&op_LOADI,
        [VM_OP_LOADNULL]       = &&op_LOADNULL,
        [VM_OP_LOADBOOL]       = &&op_LOADBOOL,
        [VM_OP_MOVE]           = &&op_MOVE,
        [VM_OP_ADD]            = &&op_ADD,
        [VM_OP_SUB]            = &&op_SUB,
        [VM_OP_MUL]            = &&op_MUL,
        [VM_OP_DIV]            = &&op_DIV,
        [VM_OP_MOD]            = &&op_MOD,
        [VM_OP_POW]            = &&op_POW,
        [VM_OP_ADDI]           = &&op_ADDI,
        [VM_OP_MULI]           = &&op_MULI,
        [VM_OP_ADDK]           = &&op_ADDK,
        [VM_OP_SUBK]           = &&op_SUBK,
        [VM_OP_MULK]           = &&op_MULK,
        [VM_OP_DIVK]           = &&op_DIVK,
        [VM_OP_MODK]           = &&op_MODK,
        [VM_OP_NEG]            = &&op_NEG,
        [VM_OP_POS]            = &&op_POS,
        [VM_OP_NOT]            = &&op_NOT,
        [VM_OP_TOBOOL]         = &&op_TOBOOL,
        [VM_OP_LT]             = &&op_LT,
        [VM_OP_LE]             = &&op_LE,
        [VM_OP_EQ]             = &&op_EQ,
        [VM_OP_NE]             = &&op_NE,
        [VM_OP_STRICT_EQ]      = &&op_STRICT_EQ,
        [VM_OP_STRICT_NE]      = &&op_STRICT_NE,
        [VM_OP_JMP]            = &&op_JMP,
        [VM_OP_JUMPIF]         = &&op_JUMPIF,
        [VM_OP_JUMPIFNOT]      = &&op_JUMPIFNOT,
        [VM_OP_JMPNOTNULL]     = &&op_JMPNOTNULL,
        [VM_OP_JGE_S]          = &&op_JGE_S,
        [VM_OP_JGT_S]          = &&op_JGT_S,
        [VM_OP_JNE_S]          = &&op_JNE_S,
        [VM_OP_JEQ_S]          = &&op_JEQ_S,
        [VM_OP_JGE_K]          = &&op_JGE_K,
        [VM_OP_JGT_K]          = &&op_JGT_K,
        [VM_OP_JLE_K]          = &&op_JLE_K,
        [VM_OP_JLT_K]          = &&op_JLT_K,
        [VM_OP_MODK_JNZ]       = &&op_MODK_JNZ,
        [VM_OP_MODK_JZ]        = &&op_MODK_JZ,
        [VM_OP_JNZ_S]          = &&op_JNZ_S,
        [VM_OP_JZ_S]           = &&op_JZ_S,
        [VM_OP_LOOP_TICK]      = &&op_LOOP_TICK,
        [VM_OP_LOOP_JMP]       = &&op_LOOP_JMP,
        [VM_OP_FORPREP_I]      = &&op_FORPREP_I,
        [VM_OP_FORLOOP_I]      = &&op_FORLOOP_I,
        [VM_OP_FOR_OF_NEXT]    = &&op_FOR_OF_NEXT,
        [VM_OP_VEC_GET_F]      = &&op_VEC_GET_F,
        [VM_OP_VEC_SET_F]      = &&op_VEC_SET_F,
        [VM_OP_VEC_ADD_F]      = &&op_VEC_ADD_F,
        [VM_OP_MATH1]          = &&op_MATH1,
        [VM_OP_MATH_MIN]       = &&op_MATH_MIN,
        [VM_OP_MATH_MAX]       = &&op_MATH_MAX,
        [VM_OP_GETFIELD_IC]    = &&op_GETFIELD_IC,
        [VM_OP_SETFIELD_IC]    = &&op_SETFIELD_IC,
        [VM_OP_GETUPVAL]       = &&op_GETUPVAL,
        [VM_OP_SETUPVAL]       = &&op_SETUPVAL,
        [VM_OP_CALL_VM]        = &&op_CALL_VM,
        [VM_OP_MAP_GET_K]      = &&op_MAP_GET_K,
        [VM_OP_MAP_INDEX]      = &&op_MAP_INDEX,
        [VM_OP_CHECK_NUM]      = &&op_CHECK_NUM,
        [VM_OP_CHECK_EXT_TYPE] = &&op_CHECK_EXT_TYPE,
        [VM_OP_CHECK_PRIM]     = &&op_CHECK_PRIM,
        [VM_OP_YIELD]          = &&op_YIELD,
        [VM_OP_AWAIT_CALL]     = &&op_YIELD,
        [VM_OP_THROW]          = &&op_YIELD,
        [VM_OP_UNWIND_JMP]     = &&op_YIELD,
        [VM_OP_END_FINALLY]    = &&op_YIELD,
        [VM_OP_RETURN]         = &&op_RETURN,
        [VM_OP_HALT]           = &&op_HALT
    };
#if defined(__x86_64__) || defined(__aarch64__) || defined(__i386__)
#define VM_NEXT() do {                                                        \
    ins = *pc++;                                                              \
    const void *vm_tgt_ = dispatch_table[VM_OP(ins)];                         \
    __asm__ volatile("" : "+r"(vm_tgt_) : "i"(__LINE__));                     \
    goto *vm_tgt_;                                                            \
} while (0)
#else
#define VM_NEXT() do { ins = *pc++; goto *dispatch_table[VM_OP(ins)]; } while (0)
#endif
#define VM_CASE(name) op_##name:
#define VM_DISPATCH_BEGIN() VM_NEXT();
#define VM_DISPATCH_END()
#else
#define VM_NEXT() break
#define VM_CASE(name) case VM_OP_##name:
#define VM_DISPATCH_BEGIN() for (;;) { ins = *pc++; switch (VM_OP(ins)) {
#define VM_DISPATCH_END() default: goto fail_aborted; } }
#endif

    const char *err_msg = NULL;
    int err_is_bounds = 0;
    int64_t err_idx_i = 0;
    double err_idx_d = 0.0;
    int err_idx_is_double = 0;
    size_t err_vec_len = 0;

    VM_DISPATCH_BEGIN()

    VM_CASE(LOADK) {
        regs[VM_A(ins)] = consts[VM_BX(ins)];
        VM_NEXT();
    }
    VM_CASE(LOADI) {
        regs[VM_A(ins)] = vm_reg_int((int64_t)VM_SBX(ins));
        VM_NEXT();
    }
    VM_CASE(LOADNULL) {
        regs[VM_A(ins)] = vm_reg_null();
        VM_NEXT();
    }
    VM_CASE(LOADBOOL) {
        regs[VM_A(ins)] = vm_reg_bool(VM_B(ins) != 0);
        VM_NEXT();
    }
    VM_CASE(MOVE) {
        regs[VM_A(ins)] = regs[VM_B(ins)];
        VM_NEXT();
    }

    VM_CASE(ADD) {
        const toad_reg_t *lp = &regs[VM_B(ins)];
        const toad_reg_t *rp = &regs[VM_C(ins)];
        if (VM_LIKELY(lp->tag == TOAD_REG_INT && rp->tag == TOAD_REG_INT)) {
            int64_t res;
            if (VM_UNLIKELY(!vm_i64_add(lp->u.i, rp->u.i, &res))) {
                err_msg = "int64 addition overflow";
                goto fail_error;
            }
            regs[VM_A(ins)] = vm_reg_int(res);
        } else if (VM_LIKELY(lp->tag == TOAD_REG_NUM && rp->tag == TOAD_REG_NUM)) {
            regs[VM_A(ins)] = vm_reg_num(lp->u.n + rp->u.n);
        } else {
            if (VM_UNLIKELY(lp->tag == TOAD_REG_UNSET || rp->tag == TOAD_REG_UNSET)) goto fail_unset;
            if (VM_UNLIKELY(lp->tag >= TOAD_REG_MAP || rp->tag >= TOAD_REG_MAP)) goto fail_nonscalar_bail;
            regs[VM_A(ins)] = vm_reg_num(vm_reg_to_double(lp) + vm_reg_to_double(rp));
        }
        VM_NEXT();
    }
    VM_CASE(SUB) {
        const toad_reg_t *lp = &regs[VM_B(ins)];
        const toad_reg_t *rp = &regs[VM_C(ins)];
        if (VM_LIKELY(lp->tag == TOAD_REG_INT && rp->tag == TOAD_REG_INT)) {
            int64_t res;
            if (VM_UNLIKELY(!vm_i64_sub(lp->u.i, rp->u.i, &res))) {
                err_msg = "int64 subtraction overflow";
                goto fail_error;
            }
            regs[VM_A(ins)] = vm_reg_int(res);
        } else if (VM_LIKELY(lp->tag == TOAD_REG_NUM && rp->tag == TOAD_REG_NUM)) {
            regs[VM_A(ins)] = vm_reg_num(lp->u.n - rp->u.n);
        } else {
            if (VM_UNLIKELY(lp->tag == TOAD_REG_UNSET || rp->tag == TOAD_REG_UNSET)) goto fail_unset;
            if (VM_UNLIKELY(lp->tag >= TOAD_REG_MAP || rp->tag >= TOAD_REG_MAP)) goto fail_nonscalar_bail;
            regs[VM_A(ins)] = vm_reg_num(vm_reg_to_double(lp) - vm_reg_to_double(rp));
        }
        VM_NEXT();
    }
    VM_CASE(MUL) {
        const toad_reg_t *lp = &regs[VM_B(ins)];
        const toad_reg_t *rp = &regs[VM_C(ins)];
        if (VM_LIKELY(lp->tag == TOAD_REG_INT && rp->tag == TOAD_REG_INT)) {
            int64_t res;
            if (VM_UNLIKELY(!vm_i64_mul(lp->u.i, rp->u.i, &res))) {
                err_msg = "int64 multiplication overflow";
                goto fail_error;
            }
            regs[VM_A(ins)] = vm_reg_int(res);
        } else if (VM_LIKELY(lp->tag == TOAD_REG_NUM && rp->tag == TOAD_REG_NUM)) {
            regs[VM_A(ins)] = vm_reg_num(lp->u.n * rp->u.n);
        } else {
            if (VM_UNLIKELY(lp->tag == TOAD_REG_UNSET || rp->tag == TOAD_REG_UNSET)) goto fail_unset;
            if (VM_UNLIKELY(lp->tag >= TOAD_REG_MAP || rp->tag >= TOAD_REG_MAP)) goto fail_nonscalar_bail;
            regs[VM_A(ins)] = vm_reg_num(vm_reg_to_double(lp) * vm_reg_to_double(rp));
        }
        VM_NEXT();
    }
    VM_CASE(DIV) {
        const toad_reg_t *lp = &regs[VM_B(ins)];
        const toad_reg_t *rp = &regs[VM_C(ins)];
        if (lp->tag == TOAD_REG_INT && rp->tag == TOAD_REG_INT) {
            if (VM_UNLIKELY(rp->u.i == 0)) { err_msg = "Division by zero"; goto fail_error; }
            if (VM_UNLIKELY(lp->u.i == INT64_MIN && rp->u.i == -1)) {
                err_msg = "int64 division overflow";
                goto fail_error;
            }
            vm_fast_i64_div(lp->u.i, rp->u.i, &regs[VM_A(ins)]);
        } else {
            if (VM_UNLIKELY(lp->tag == TOAD_REG_UNSET || rp->tag == TOAD_REG_UNSET)) goto fail_unset;
            if (VM_UNLIKELY(lp->tag >= TOAD_REG_MAP || rp->tag >= TOAD_REG_MAP)) goto fail_nonscalar_bail;
            double dl = vm_reg_to_double(lp);
            double dr = vm_reg_to_double(rp);
            if (VM_UNLIKELY(fabs(dr) < 1e-15)) { err_msg = "Division by zero"; goto fail_error; }
            regs[VM_A(ins)] = vm_reg_num(dl / dr);
        }
        VM_NEXT();
    }
    VM_CASE(MOD) {
        const toad_reg_t *lp = &regs[VM_B(ins)];
        const toad_reg_t *rp = &regs[VM_C(ins)];
        if (VM_LIKELY(lp->tag == TOAD_REG_INT && rp->tag == TOAD_REG_INT)) {
            if (VM_UNLIKELY(rp->u.i == 0)) { err_msg = "Modulo by zero"; goto fail_error; }
            regs[VM_A(ins)] = vm_reg_int(vm_fast_i64_mod(lp->u.i, rp->u.i));
        } else {
            if (VM_UNLIKELY(lp->tag == TOAD_REG_UNSET || rp->tag == TOAD_REG_UNSET)) goto fail_unset;
            if (VM_UNLIKELY(lp->tag >= TOAD_REG_MAP || rp->tag >= TOAD_REG_MAP)) goto fail_nonscalar_bail;
            double dl = vm_reg_to_double(lp);
            double dr = vm_reg_to_double(rp);
            if (VM_UNLIKELY(fabs(dr) < 1e-15)) { err_msg = "Modulo by zero"; goto fail_error; }
            regs[VM_A(ins)] = vm_reg_num(fmod(dl, dr));
        }
        VM_NEXT();
    }
    VM_CASE(POW) {
        const toad_reg_t *lp = &regs[VM_B(ins)];
        const toad_reg_t *rp = &regs[VM_C(ins)];
        if (VM_UNLIKELY(lp->tag == TOAD_REG_UNSET || rp->tag == TOAD_REG_UNSET)) goto fail_unset;
        if (VM_UNLIKELY(lp->tag >= TOAD_REG_MAP || rp->tag >= TOAD_REG_MAP)) goto fail_nonscalar_bail;
        regs[VM_A(ins)] = vm_reg_num(pow(vm_reg_to_double(lp), vm_reg_to_double(rp)));
        VM_NEXT();
    }

    VM_CASE(ADDI) {
        const toad_reg_t *lp = &regs[VM_B(ins)];
        int64_t imm = (int64_t)VM_C_S8(ins);
        if (VM_LIKELY(lp->tag == TOAD_REG_INT)) {
            int64_t res;
            if (VM_UNLIKELY(!vm_i64_add(lp->u.i, imm, &res))) {
                err_msg = imm >= 0 ? "int64 addition overflow" : "int64 subtraction overflow";
                goto fail_error;
            }
            regs[VM_A(ins)] = vm_reg_int(res);
        } else if (VM_LIKELY(lp->tag == TOAD_REG_NUM)) {
            regs[VM_A(ins)] = vm_reg_num(lp->u.n + (double)imm);
        } else {
            if (VM_UNLIKELY(lp->tag == TOAD_REG_UNSET)) goto fail_unset;
            if (VM_UNLIKELY(lp->tag >= TOAD_REG_MAP)) goto fail_nonscalar_bail;
            regs[VM_A(ins)] = vm_reg_num(vm_reg_to_double(lp) + (double)imm);
        }
        VM_NEXT();
    }
    VM_CASE(MULI) {
        const toad_reg_t *lp = &regs[VM_B(ins)];
        int64_t imm = (int64_t)VM_C_S8(ins);
        if (VM_LIKELY(lp->tag == TOAD_REG_INT)) {
            int64_t res;
            if (VM_UNLIKELY(!vm_i64_mul(lp->u.i, imm, &res))) {
                err_msg = "int64 multiplication overflow";
                goto fail_error;
            }
            regs[VM_A(ins)] = vm_reg_int(res);
        } else if (VM_LIKELY(lp->tag == TOAD_REG_NUM)) {
            regs[VM_A(ins)] = vm_reg_num(lp->u.n * (double)imm);
        } else {
            if (VM_UNLIKELY(lp->tag == TOAD_REG_UNSET)) goto fail_unset;
            if (VM_UNLIKELY(lp->tag >= TOAD_REG_MAP)) goto fail_nonscalar_bail;
            regs[VM_A(ins)] = vm_reg_num(vm_reg_to_double(lp) * (double)imm);
        }
        VM_NEXT();
    }
    VM_CASE(ADDK) {
        const toad_reg_t *lp = &regs[VM_B(ins)];
        const toad_reg_t *rp = &consts[VM_C(ins)];
        if (VM_LIKELY(lp->tag == TOAD_REG_INT && rp->tag == TOAD_REG_INT)) {
            int64_t res;
            if (VM_UNLIKELY(!vm_i64_add(lp->u.i, rp->u.i, &res))) {
                err_msg = "int64 addition overflow";
                goto fail_error;
            }
            regs[VM_A(ins)] = vm_reg_int(res);
        } else if (VM_LIKELY(lp->tag == TOAD_REG_NUM && rp->tag == TOAD_REG_NUM)) {
            regs[VM_A(ins)] = vm_reg_num(lp->u.n + rp->u.n);
        } else {
            if (VM_UNLIKELY(lp->tag == TOAD_REG_UNSET)) goto fail_unset;
            if (VM_UNLIKELY(lp->tag >= TOAD_REG_MAP)) goto fail_nonscalar_bail;
            regs[VM_A(ins)] = vm_reg_num(vm_reg_to_double(lp) + vm_reg_to_double(rp));
        }
        VM_NEXT();
    }
    VM_CASE(SUBK) {
        const toad_reg_t *lp = &regs[VM_B(ins)];
        const toad_reg_t *rp = &consts[VM_C(ins)];
        if (VM_LIKELY(lp->tag == TOAD_REG_INT && rp->tag == TOAD_REG_INT)) {
            int64_t res;
            if (VM_UNLIKELY(!vm_i64_sub(lp->u.i, rp->u.i, &res))) {
                err_msg = "int64 subtraction overflow";
                goto fail_error;
            }
            regs[VM_A(ins)] = vm_reg_int(res);
        } else if (VM_LIKELY(lp->tag == TOAD_REG_NUM && rp->tag == TOAD_REG_NUM)) {
            regs[VM_A(ins)] = vm_reg_num(lp->u.n - rp->u.n);
        } else {
            if (VM_UNLIKELY(lp->tag == TOAD_REG_UNSET)) goto fail_unset;
            if (VM_UNLIKELY(lp->tag >= TOAD_REG_MAP)) goto fail_nonscalar_bail;
            regs[VM_A(ins)] = vm_reg_num(vm_reg_to_double(lp) - vm_reg_to_double(rp));
        }
        VM_NEXT();
    }
    VM_CASE(MULK) {
        const toad_reg_t *lp = &regs[VM_B(ins)];
        const toad_reg_t *rp = &consts[VM_C(ins)];
        if (lp->tag == TOAD_REG_INT && rp->tag == TOAD_REG_INT) {
            int64_t res;
            if (VM_UNLIKELY(!vm_i64_mul(lp->u.i, rp->u.i, &res))) {
                err_msg = "int64 multiplication overflow";
                goto fail_error;
            }
            regs[VM_A(ins)] = vm_reg_int(res);
        } else if (VM_LIKELY(lp->tag == TOAD_REG_NUM && rp->tag == TOAD_REG_NUM)) {
            regs[VM_A(ins)] = vm_reg_num(lp->u.n * rp->u.n);
        } else {
            if (VM_UNLIKELY(lp->tag == TOAD_REG_UNSET)) goto fail_unset;
            if (VM_UNLIKELY(lp->tag >= TOAD_REG_MAP)) goto fail_nonscalar_bail;
            regs[VM_A(ins)] = vm_reg_num(vm_reg_to_double(lp) * vm_reg_to_double(rp));
        }
        VM_NEXT();
    }
    VM_CASE(DIVK) {
        const toad_reg_t *lp = &regs[VM_B(ins)];
        const toad_reg_t *rp = &consts[VM_C(ins)];
        if (VM_LIKELY(lp->tag == TOAD_REG_INT && rp->tag == TOAD_REG_INT)) {
            if (VM_UNLIKELY(rp->u.i == 0)) { err_msg = "Division by zero"; goto fail_error; }
            if (VM_UNLIKELY(lp->u.i == INT64_MIN && rp->u.i == -1)) {
                err_msg = "int64 division overflow";
                goto fail_error;
            }
            vm_fast_i64_div(lp->u.i, rp->u.i, &regs[VM_A(ins)]);
        } else {
            if (VM_UNLIKELY(lp->tag == TOAD_REG_UNSET)) goto fail_unset;
            if (VM_UNLIKELY(lp->tag >= TOAD_REG_MAP)) goto fail_nonscalar_bail;
            double dr = vm_reg_to_double(rp);
            if (VM_UNLIKELY(fabs(dr) < 1e-15)) { err_msg = "Division by zero"; goto fail_error; }
            regs[VM_A(ins)] = vm_reg_num(vm_reg_to_double(lp) / dr);
        }
        VM_NEXT();
    }
    VM_CASE(MODK) {
        const toad_reg_t *lp = &regs[VM_B(ins)];
        const toad_reg_t *rp = &consts[VM_C(ins)];
        if (VM_LIKELY(lp->tag == TOAD_REG_INT && rp->tag == TOAD_REG_INT)) {
            if (VM_UNLIKELY(rp->u.i == 0)) { err_msg = "Modulo by zero"; goto fail_error; }
            regs[VM_A(ins)] = vm_reg_int(vm_fast_i64_mod(lp->u.i, rp->u.i));
        } else {
            if (VM_UNLIKELY(lp->tag == TOAD_REG_UNSET)) goto fail_unset;
            if (VM_UNLIKELY(lp->tag >= TOAD_REG_MAP)) goto fail_nonscalar_bail;
            double dr = vm_reg_to_double(rp);
            if (VM_UNLIKELY(fabs(dr) < 1e-15)) { err_msg = "Modulo by zero"; goto fail_error; }
            regs[VM_A(ins)] = vm_reg_num(fmod(vm_reg_to_double(lp), dr));
        }
        VM_NEXT();
    }

    VM_CASE(NEG) {
        const toad_reg_t *rp = &regs[VM_B(ins)];
        if (rp->tag == TOAD_REG_INT) {
            if (VM_UNLIKELY(rp->u.i == INT64_MIN)) regs[VM_A(ins)] = vm_reg_num(-(double)rp->u.i);
            else regs[VM_A(ins)] = vm_reg_int(-rp->u.i);
        } else if (rp->tag == TOAD_REG_NUM) {
            regs[VM_A(ins)] = vm_reg_num(-rp->u.n);
        } else if (rp->tag == TOAD_REG_BOOL) {
            regs[VM_A(ins)] = vm_reg_num(rp->u.b ? -1.0 : -0.0);
        } else if (rp->tag == TOAD_REG_NULL) {
            regs[VM_A(ins)] = vm_reg_num(-0.0);
        } else if (rp->tag == TOAD_REG_UNSET) {
            goto fail_unset;
        } else {
            goto fail_nonscalar_bail;
        }
        VM_NEXT();
    }
    VM_CASE(POS) {
        const toad_reg_t *rp = &regs[VM_B(ins)];
        if (rp->tag == TOAD_REG_INT || rp->tag == TOAD_REG_NUM) regs[VM_A(ins)] = *rp;
        else if (rp->tag == TOAD_REG_BOOL) regs[VM_A(ins)] = vm_reg_num(rp->u.b ? 1.0 : 0.0);
        else if (rp->tag == TOAD_REG_NULL) regs[VM_A(ins)] = vm_reg_num(0.0);
        else if (rp->tag == TOAD_REG_UNSET) goto fail_unset;
        else goto fail_nonscalar_bail;
        VM_NEXT();
    }
    VM_CASE(NOT) {
        const toad_reg_t *rp = &regs[VM_B(ins)];
        if (VM_UNLIKELY(rp->tag == TOAD_REG_UNSET)) goto fail_unset;
        regs[VM_A(ins)] = vm_reg_bool(!vm_reg_truthy(rp));
        VM_NEXT();
    }
    VM_CASE(TOBOOL) {
        const toad_reg_t *rp = &regs[VM_B(ins)];
        if (VM_UNLIKELY(rp->tag == TOAD_REG_UNSET)) goto fail_unset;
        regs[VM_A(ins)] = vm_reg_bool(vm_reg_truthy(rp));
        VM_NEXT();
    }

    VM_CASE(LT) {
        const toad_reg_t *lp = &regs[VM_B(ins)], *rp = &regs[VM_C(ins)];
        if (VM_UNLIKELY(lp->tag == TOAD_REG_UNSET || rp->tag == TOAD_REG_UNSET)) goto fail_unset;
        if (VM_UNLIKELY(lp->tag >= TOAD_REG_MAP || rp->tag >= TOAD_REG_MAP)) goto fail_nonscalar_bail;
        regs[VM_A(ins)] = vm_reg_bool(vm_reg_lt(lp, rp));
        VM_NEXT();
    }
    VM_CASE(LE) {
        const toad_reg_t *lp = &regs[VM_B(ins)], *rp = &regs[VM_C(ins)];
        if (VM_UNLIKELY(lp->tag == TOAD_REG_UNSET || rp->tag == TOAD_REG_UNSET)) goto fail_unset;
        if (VM_UNLIKELY(lp->tag >= TOAD_REG_MAP || rp->tag >= TOAD_REG_MAP)) goto fail_nonscalar_bail;
        regs[VM_A(ins)] = vm_reg_bool(vm_reg_le(lp, rp));
        VM_NEXT();
    }
    VM_CASE(EQ) {
        const toad_reg_t *lp = &regs[VM_B(ins)], *rp = &regs[VM_C(ins)];
        if (VM_UNLIKELY(lp->tag == TOAD_REG_UNSET || rp->tag == TOAD_REG_UNSET)) goto fail_unset;
        if (VM_UNLIKELY(!vm_reg_eq_supported(lp, rp))) goto fail_nonscalar_bail;
        regs[VM_A(ins)] = vm_reg_bool(vm_reg_eq(lp, rp));
        VM_NEXT();
    }
    VM_CASE(NE) {
        const toad_reg_t *lp = &regs[VM_B(ins)], *rp = &regs[VM_C(ins)];
        if (VM_UNLIKELY(lp->tag == TOAD_REG_UNSET || rp->tag == TOAD_REG_UNSET)) goto fail_unset;
        if (VM_UNLIKELY(!vm_reg_eq_supported(lp, rp))) goto fail_nonscalar_bail;
        regs[VM_A(ins)] = vm_reg_bool(!vm_reg_eq(lp, rp));
        VM_NEXT();
    }
    VM_CASE(STRICT_EQ) {
        const toad_reg_t *lp = &regs[VM_B(ins)], *rp = &regs[VM_C(ins)];
        if (VM_UNLIKELY(lp->tag == TOAD_REG_UNSET || rp->tag == TOAD_REG_UNSET)) goto fail_unset;
        regs[VM_A(ins)] = vm_reg_bool(vm_reg_strict_eq(lp, rp));
        VM_NEXT();
    }
    VM_CASE(STRICT_NE) {
        const toad_reg_t *lp = &regs[VM_B(ins)], *rp = &regs[VM_C(ins)];
        if (VM_UNLIKELY(lp->tag == TOAD_REG_UNSET || rp->tag == TOAD_REG_UNSET)) goto fail_unset;
        regs[VM_A(ins)] = vm_reg_bool(!vm_reg_strict_eq(lp, rp));
        VM_NEXT();
    }

    VM_CASE(JMP) {
        pc += VM_SBX(ins);
        VM_NEXT();
    }
    VM_CASE(JUMPIF) {
        const toad_reg_t *rp = &regs[VM_A(ins)];
        if (VM_UNLIKELY(rp->tag == TOAD_REG_UNSET)) goto fail_unset;
        if (vm_reg_truthy(rp)) pc += VM_SBX(ins);
        VM_NEXT();
    }
    VM_CASE(JUMPIFNOT) {
        const toad_reg_t *rp = &regs[VM_A(ins)];
        if (VM_UNLIKELY(rp->tag == TOAD_REG_UNSET)) goto fail_unset;
        if (!vm_reg_truthy(rp)) pc += VM_SBX(ins);
        VM_NEXT();
    }
    VM_CASE(JMPNOTNULL) {
        const toad_reg_t *rp = &regs[VM_A(ins)];
        if (VM_UNLIKELY(rp->tag == TOAD_REG_UNSET)) goto fail_unset;
        if (rp->tag != TOAD_REG_NULL) pc += VM_SBX(ins);
        VM_NEXT();
    }
    VM_CASE(JGE_S) {
        const toad_reg_t *lp = &regs[VM_A(ins)], *rp = &regs[VM_B(ins)];
        if (VM_LIKELY(lp->tag == TOAD_REG_INT && rp->tag == TOAD_REG_INT)) {
            if (!(lp->u.i < rp->u.i)) pc += VM_C_S8(ins);
        } else if (VM_LIKELY(lp->tag == TOAD_REG_NUM && rp->tag == TOAD_REG_NUM)) {
            if (!(lp->u.n < rp->u.n)) pc += VM_C_S8(ins);
        } else {
            if (VM_UNLIKELY(lp->tag == TOAD_REG_UNSET || rp->tag == TOAD_REG_UNSET)) goto fail_unset;
            if (VM_UNLIKELY(lp->tag >= TOAD_REG_MAP || rp->tag >= TOAD_REG_MAP)) goto fail_nonscalar_bail;
            if (!vm_reg_lt_slow(lp, rp)) pc += VM_C_S8(ins);
        }
        VM_NEXT();
    }
    VM_CASE(JGT_S) {
        const toad_reg_t *lp = &regs[VM_A(ins)], *rp = &regs[VM_B(ins)];
        if (VM_LIKELY(lp->tag == TOAD_REG_INT && rp->tag == TOAD_REG_INT)) {
            if (!(lp->u.i <= rp->u.i)) pc += VM_C_S8(ins);
        } else if (VM_LIKELY(lp->tag == TOAD_REG_NUM && rp->tag == TOAD_REG_NUM)) {
            if (!(lp->u.n <= rp->u.n)) pc += VM_C_S8(ins);
        } else {
            if (VM_UNLIKELY(lp->tag == TOAD_REG_UNSET || rp->tag == TOAD_REG_UNSET)) goto fail_unset;
            if (VM_UNLIKELY(lp->tag >= TOAD_REG_MAP || rp->tag >= TOAD_REG_MAP)) goto fail_nonscalar_bail;
            if (!vm_reg_le_slow(lp, rp)) pc += VM_C_S8(ins);
        }
        VM_NEXT();
    }
    VM_CASE(JNE_S) {
        const toad_reg_t *lp = &regs[VM_A(ins)], *rp = &regs[VM_B(ins)];
        if (VM_LIKELY(lp->tag == TOAD_REG_INT && rp->tag == TOAD_REG_INT)) {
            if (lp->u.i != rp->u.i) pc += VM_C_S8(ins);
        } else {
            if (VM_UNLIKELY(lp->tag == TOAD_REG_UNSET || rp->tag == TOAD_REG_UNSET)) goto fail_unset;
            if (VM_UNLIKELY(!vm_reg_eq_supported(lp, rp))) goto fail_nonscalar_bail;
            if (!vm_reg_eq_slow(lp, rp)) pc += VM_C_S8(ins);
        }
        VM_NEXT();
    }
    VM_CASE(JEQ_S) {
        const toad_reg_t *lp = &regs[VM_A(ins)], *rp = &regs[VM_B(ins)];
        if (VM_LIKELY(lp->tag == TOAD_REG_INT && rp->tag == TOAD_REG_INT)) {
            if (lp->u.i == rp->u.i) pc += VM_C_S8(ins);
        } else {
            if (VM_UNLIKELY(lp->tag == TOAD_REG_UNSET || rp->tag == TOAD_REG_UNSET)) goto fail_unset;
            if (VM_UNLIKELY(!vm_reg_eq_supported(lp, rp))) goto fail_nonscalar_bail;
            if (vm_reg_eq_slow(lp, rp)) pc += VM_C_S8(ins);
        }
        VM_NEXT();
    }
    VM_CASE(JGE_K) {
        const toad_reg_t *lp = &regs[VM_A(ins)], *rp = &consts[VM_B(ins)];
        if (VM_LIKELY(lp->tag == TOAD_REG_INT && rp->tag == TOAD_REG_INT)) {
            if (!(lp->u.i < rp->u.i)) pc += VM_C_S8(ins);
        } else if (VM_LIKELY(lp->tag == TOAD_REG_NUM && rp->tag == TOAD_REG_NUM)) {
            if (!(lp->u.n < rp->u.n)) pc += VM_C_S8(ins);
        } else {
            if (VM_UNLIKELY(lp->tag == TOAD_REG_UNSET)) goto fail_unset;
            if (VM_UNLIKELY(lp->tag >= TOAD_REG_MAP || rp->tag >= TOAD_REG_MAP)) goto fail_nonscalar_bail;
            if (!vm_reg_lt_slow(lp, rp)) pc += VM_C_S8(ins);
        }
        VM_NEXT();
    }
    VM_CASE(JGT_K) {
        const toad_reg_t *lp = &regs[VM_A(ins)], *rp = &consts[VM_B(ins)];
        if (VM_LIKELY(lp->tag == TOAD_REG_INT && rp->tag == TOAD_REG_INT)) {
            if (!(lp->u.i <= rp->u.i)) pc += VM_C_S8(ins);
        } else if (VM_LIKELY(lp->tag == TOAD_REG_NUM && rp->tag == TOAD_REG_NUM)) {
            if (!(lp->u.n <= rp->u.n)) pc += VM_C_S8(ins);
        } else {
            if (VM_UNLIKELY(lp->tag == TOAD_REG_UNSET)) goto fail_unset;
            if (VM_UNLIKELY(lp->tag >= TOAD_REG_MAP || rp->tag >= TOAD_REG_MAP)) goto fail_nonscalar_bail;
            if (!vm_reg_le_slow(lp, rp)) pc += VM_C_S8(ins);
        }
        VM_NEXT();
    }
    VM_CASE(JLE_K) {
        const toad_reg_t *lp = &regs[VM_A(ins)], *rp = &consts[VM_B(ins)];
        if (VM_LIKELY(lp->tag == TOAD_REG_INT && rp->tag == TOAD_REG_INT)) {
            if (!(lp->u.i > rp->u.i)) pc += VM_C_S8(ins);
        } else if (VM_LIKELY(lp->tag == TOAD_REG_NUM && rp->tag == TOAD_REG_NUM)) {
            if (!(lp->u.n > rp->u.n)) pc += VM_C_S8(ins);
        } else {
            if (VM_UNLIKELY(lp->tag == TOAD_REG_UNSET)) goto fail_unset;
            if (VM_UNLIKELY(lp->tag >= TOAD_REG_MAP || rp->tag >= TOAD_REG_MAP)) goto fail_nonscalar_bail;
            if (!vm_reg_lt_slow(rp, lp)) pc += VM_C_S8(ins);
        }
        VM_NEXT();
    }
    VM_CASE(JLT_K) {
        const toad_reg_t *lp = &regs[VM_A(ins)], *rp = &consts[VM_B(ins)];
        if (VM_LIKELY(lp->tag == TOAD_REG_INT && rp->tag == TOAD_REG_INT)) {
            if (!(lp->u.i >= rp->u.i)) pc += VM_C_S8(ins);
        } else if (VM_LIKELY(lp->tag == TOAD_REG_NUM && rp->tag == TOAD_REG_NUM)) {
            if (!(lp->u.n >= rp->u.n)) pc += VM_C_S8(ins);
        } else {
            if (VM_UNLIKELY(lp->tag == TOAD_REG_UNSET)) goto fail_unset;
            if (VM_UNLIKELY(lp->tag >= TOAD_REG_MAP || rp->tag >= TOAD_REG_MAP)) goto fail_nonscalar_bail;
            if (!vm_reg_le_slow(rp, lp)) pc += VM_C_S8(ins);
        }
        VM_NEXT();
    }
    VM_CASE(MODK_JNZ) {
        const toad_reg_t *lp = &regs[VM_A(ins)], *rp = &consts[VM_B(ins)];
        if (VM_LIKELY(lp->tag == TOAD_REG_INT && rp->tag == TOAD_REG_INT)) {
            if (VM_UNLIKELY(rp->u.i == 0)) { err_msg = "Modulo by zero"; goto fail_error; }
            if (vm_fast_i64_mod(lp->u.i, rp->u.i) != 0) pc += VM_C_S8(ins);
        } else {
            if (VM_UNLIKELY(lp->tag == TOAD_REG_UNSET)) goto fail_unset;
            if (VM_UNLIKELY(lp->tag >= TOAD_REG_MAP)) goto fail_nonscalar_bail;
            double dr = vm_reg_to_double(rp);
            if (VM_UNLIKELY(fabs(dr) < 1e-15)) { err_msg = "Modulo by zero"; goto fail_error; }
            if (fabs(fmod(vm_reg_to_double(lp), dr)) >= 1e-9) pc += VM_C_S8(ins);
        }
        VM_NEXT();
    }
    VM_CASE(MODK_JZ) {
        const toad_reg_t *lp = &regs[VM_A(ins)], *rp = &consts[VM_B(ins)];
        if (VM_LIKELY(lp->tag == TOAD_REG_INT && rp->tag == TOAD_REG_INT)) {
            if (VM_UNLIKELY(rp->u.i == 0)) { err_msg = "Modulo by zero"; goto fail_error; }
            if (vm_fast_i64_mod(lp->u.i, rp->u.i) == 0) pc += VM_C_S8(ins);
        } else {
            if (VM_UNLIKELY(lp->tag == TOAD_REG_UNSET)) goto fail_unset;
            if (VM_UNLIKELY(lp->tag >= TOAD_REG_MAP)) goto fail_nonscalar_bail;
            double dr = vm_reg_to_double(rp);
            if (VM_UNLIKELY(fabs(dr) < 1e-15)) { err_msg = "Modulo by zero"; goto fail_error; }
            if (fabs(fmod(vm_reg_to_double(lp), dr)) < 1e-9) pc += VM_C_S8(ins);
        }
        VM_NEXT();
    }
    VM_CASE(JNZ_S) {
        toad_reg_t l = regs[VM_A(ins)];
        if (VM_LIKELY(l.tag == TOAD_REG_INT)) {
            if (l.u.i != 0) pc += VM_SBX(ins);
        } else if (l.tag == TOAD_REG_NUM) {
            if (fabs(l.u.n) >= 1e-9) pc += VM_SBX(ins);
        } else if (l.tag == TOAD_REG_BOOL) {
            if (l.u.b != 0) pc += VM_SBX(ins);
        } else if (l.tag == TOAD_REG_NULL) {
            pc += VM_SBX(ins);
        } else if (l.tag >= TOAD_REG_MAP) {
            goto fail_nonscalar_bail;
        } else {
            goto fail_unset;
        }
        VM_NEXT();
    }
    VM_CASE(JZ_S) {
        toad_reg_t l = regs[VM_A(ins)];
        if (VM_LIKELY(l.tag == TOAD_REG_INT)) {
            if (l.u.i == 0) pc += VM_SBX(ins);
        } else if (l.tag == TOAD_REG_NUM) {
            if (fabs(l.u.n) < 1e-9) pc += VM_SBX(ins);
        } else if (l.tag == TOAD_REG_BOOL) {
            if (l.u.b == 0) pc += VM_SBX(ins);
        } else if (l.tag == TOAD_REG_NULL) {
            /* null != 0 is true -> do not jump */
        } else if (l.tag >= TOAD_REG_MAP) {
            goto fail_nonscalar_bail;
        } else {
            goto fail_unset;
        }
        VM_NEXT();
    }

    VM_CASE(LOOP_TICK) {
        uint32_t cost = VM_BX(ins);
        if (VM_UNLIKELY(loops_rem == 0)) {
            if (!vm_slow_loop_tick(env, cost)) goto fail_aborted;
        } else {
            --loops_rem;
            if (VM_UNLIKELY(nodes_rem < cost)) goto fail_node_limit;
            nodes_rem -= cost;
        }
        VM_NEXT();
    }

    VM_CASE(LOOP_JMP) {
        uint32_t cost = VM_A(ins);
        if (VM_UNLIKELY(loops_rem == 0)) {
            if (!vm_slow_loop_tick(env, cost)) goto fail_aborted;
        } else {
            --loops_rem;
            if (VM_UNLIKELY(nodes_rem < cost)) goto fail_node_limit;
            nodes_rem -= cost;
        }
        pc += VM_SBX(ins);
        VM_NEXT();
    }

    VM_CASE(FORPREP_I) {
        const toad_vm_for_meta_t *m = &cur_chunk->for_meta[VM_A(ins)];
        int64_t idx = regs[m->var_reg].u.i;
        int64_t lim = regs[m->limit_reg].u.i;
        int cont = 0;
        switch (m->op) {
            case 0: cont = idx < lim; break;
            case 1: cont = idx <= lim; break;
            case 2: cont = idx > lim; break;
            case 3: cont = idx >= lim; break;
        }
        if (!cont) {
            pc += VM_SBX(ins);
        } else {
            if (VM_UNLIKELY(loops_rem == 0)) {
                if (!vm_slow_loop_tick(env, m->tick_nodes)) goto fail_aborted;
            } else {
                --loops_rem;
                if (VM_UNLIKELY(nodes_rem < m->tick_nodes)) goto fail_node_limit;
                nodes_rem -= m->tick_nodes;
            }
        }
        VM_NEXT();
    }

    VM_CASE(FORLOOP_I) {
        const toad_vm_for_meta_t *m = &cur_chunk->for_meta[VM_A(ins)];
        int64_t cur = regs[m->var_reg].u.i;
        int64_t lim = regs[m->limit_reg].u.i;
        int64_t next;
        if (VM_LIKELY(m->step == 1 && m->op == 0)) {
            next = cur + 1;
            regs[m->var_reg].u.i = next;
            if (VM_LIKELY(next < lim)) {
                if (VM_UNLIKELY(loops_rem == 0)) {
                    if (!vm_slow_loop_tick(env, m->tick_nodes)) goto fail_aborted;
                } else {
                    --loops_rem;
                    if (VM_UNLIKELY(nodes_rem < m->tick_nodes)) goto fail_node_limit;
                    nodes_rem -= m->tick_nodes;
                }
                pc += VM_SBX(ins);
            }
            VM_NEXT();
        }
        if (VM_UNLIKELY(!vm_i64_add(cur, (int64_t)m->step, &next))) {
            err_msg = m->step > 0 ? "int64 addition overflow" : "int64 subtraction overflow";
            goto fail_error;
        }
        regs[m->var_reg].u.i = next;
        int cont = 0;
        switch (m->op) {
            case 0: cont = next < lim; break;
            case 1: cont = next <= lim; break;
            case 2: cont = next > lim; break;
            case 3: cont = next >= lim; break;
        }
        if (VM_LIKELY(cont)) {
            if (VM_UNLIKELY(loops_rem == 0)) {
                if (!vm_slow_loop_tick(env, m->tick_nodes)) goto fail_aborted;
            } else {
                --loops_rem;
                if (VM_UNLIKELY(nodes_rem < m->tick_nodes)) goto fail_node_limit;
                nodes_rem -= m->tick_nodes;
            }
            pc += VM_SBX(ins);
        }
        VM_NEXT();
    }

    VM_CASE(FOR_OF_NEXT) {
        if (VM_UNLIKELY(!for_of)) goto fail_aborted;
        uint8_t dst = VM_A(ins);
        if (for_of->is_vec) {
            if (for_of->vec_idx >= for_of->vec_len) {
                for_of->exhausted = 1;
                pc += VM_SBX(ins);
                VM_NEXT();
            }
            uint32_t cost = cur_chunk->entry_nodes;
            if (VM_UNLIKELY(loops_rem == 0)) {
                if (!vm_slow_loop_tick(env, cost)) goto fail_aborted;
            } else {
                --loops_rem;
                if (VM_UNLIKELY(nodes_rem < cost)) goto fail_node_limit;
                nodes_rem -= cost;
            }
            regs[dst] = vm_reg_num(for_of->vec_data[for_of->vec_idx++]);
            VM_NEXT();
        }
        toad_coroutine_t *g = for_of->gen;
        if (VM_UNLIKELY(g->state == TOAD_CORO_DONE)) {
            for_of->exhausted = 1;
            pc += VM_SBX(ins);
            VM_NEXT();
        }
        if (VM_LIKELY(for_of->fast_gen)) {
            g->state = TOAD_CORO_RUNNING;
            int vrc = vm_coro_step_core(for_of->vcoro, TOAD_GEN_NEXT,
                                        (toad_value_t){.type = TOAD_VAL_NULL},
                                        for_of->gcontract, env, NULL,
                                        &regs[dst], &loops_rem, &nodes_rem);
            if (VM_LIKELY(vrc == 2)) {
                g->state = TOAD_CORO_SUSPENDED;
            } else if (vrc == 1) {
                toad_generator_finish(g);
                for_of->exhausted = 1;
                pc += VM_SBX(ins);
                VM_NEXT();
            } else {
                toad_generator_finish(g);
                for_of->exhausted = 1;
                goto fail_aborted;
            }
        } else {
            vm_sync_budgets(env, has_safe_point, loops_rem, nodes_rem);
            toad_value_t item = {.type = TOAD_VAL_NULL};
            toad_coro_step_status_t st = toad_coro_step(
                g, TOAD_GEN_NEXT, (toad_value_t){.type = TOAD_VAL_NULL}, env, &item);
            if (!has_safe_point) {
                loops_rem = env->curr_loop_iterations <= env->max_loop_iterations
                                ? env->max_loop_iterations - env->curr_loop_iterations : 0u;
                nodes_rem = env->curr_nodes <= env->max_nodes
                                ? env->max_nodes - env->curr_nodes : 0u;
            }
            if (st == TOAD_STEP_DONE) {
                toad_value_destroy(&item);
                for_of->exhausted = 1;
                pc += VM_SBX(ins);
                VM_NEXT();
            }
            if (st != TOAD_STEP_YIELDED) {
                toad_value_destroy(&item);
                for_of->exhausted = 1;
                goto fail_aborted;
            }
            if (VM_UNLIKELY(!vm_reg_from_value_ptr(&item, &regs[dst]))) {
                toad_value_destroy(&item);
                err_msg = "Unexpected non-scalar yielded value";
                goto fail_error;
            }
            toad_value_destroy(&item);
        }
        uint32_t cost = cur_chunk->entry_nodes;
        if (VM_UNLIKELY(loops_rem == 0)) {
            if (!vm_slow_loop_tick(env, cost)) goto fail_aborted;
        } else {
            --loops_rem;
            if (VM_UNLIKELY(nodes_rem < cost)) goto fail_node_limit;
            nodes_rem -= cost;
        }
        VM_NEXT();
    }

    VM_CASE(VEC_GET_F) {
        const vm_vec_view_t *v = &vecs[VM_B(ins)];
        toad_reg_t idxr = regs[VM_C(ins)];
        size_t pos;
        if (VM_LIKELY(idxr.tag == TOAD_REG_INT)) {
            if (VM_UNLIKELY(idxr.u.i < 0 || (uint64_t)idxr.u.i >= v->len)) {
                err_is_bounds = 1;
                err_idx_is_double = 0;
                err_idx_i = idxr.u.i;
                err_vec_len = v->len;
                goto fail_error;
            }
            pos = (size_t)idxr.u.i;
        } else if (idxr.tag == TOAD_REG_NUM) {
            double d = trunc(idxr.u.n);
            if (VM_UNLIKELY(!isfinite(d) || d < 0.0 || d >= (double)v->len)) {
                err_is_bounds = 1;
                err_idx_is_double = 1;
                err_idx_d = d;
                err_vec_len = v->len;
                goto fail_error;
            }
            pos = (size_t)d;
        } else {
            err_msg = "Invalid indexing: expected vector[number]";
            goto fail_error;
        }
        regs[VM_A(ins)] = vm_reg_num(v->data[pos]);
        VM_NEXT();
    }

    VM_CASE(VEC_SET_F) {
        const vm_vec_view_t *v = &vecs[VM_A(ins)];
        toad_reg_t idxr = regs[VM_B(ins)];
        toad_reg_t valr = regs[VM_C(ins)];
        size_t pos;
        if (VM_LIKELY(idxr.tag == TOAD_REG_INT)) {
            if (VM_UNLIKELY(idxr.u.i < 0 || (uint64_t)idxr.u.i >= v->len)) {
                err_is_bounds = 1;
                err_idx_is_double = 0;
                err_idx_i = idxr.u.i;
                err_vec_len = v->len;
                goto fail_error;
            }
            pos = (size_t)idxr.u.i;
        } else if (idxr.tag == TOAD_REG_NUM) {
            double d = trunc(idxr.u.n);
            if (VM_UNLIKELY(!isfinite(d) || d < 0.0 || d >= (double)v->len)) {
                err_is_bounds = 1;
                err_idx_is_double = 1;
                err_idx_d = d;
                err_vec_len = v->len;
                goto fail_error;
            }
            pos = (size_t)d;
        } else {
            err_msg = "Invalid indexing: expected vector[number]";
            goto fail_error;
        }
        if (VM_LIKELY(valr.tag == TOAD_REG_NUM)) {
            v->data[pos] = valr.u.n;
        } else if (VM_LIKELY(valr.tag == TOAD_REG_INT &&
                             valr.u.i >= -INT64_C(9007199254740991) &&
                             valr.u.i <= INT64_C(9007199254740991))) {
            v->data[pos] = (double)valr.u.i;
        } else {
            err_msg = "Cannot write non-numeric value to fast vector";
            goto fail_error;
        }
        VM_NEXT();
    }

    VM_CASE(VEC_ADD_F) {
        const vm_vec_view_t *v = &vecs[VM_A(ins)];
        toad_reg_t idxr = regs[VM_B(ins)];
        toad_reg_t valr = regs[VM_C(ins)];
        size_t pos;
        if (VM_LIKELY(idxr.tag == TOAD_REG_INT)) {
            if (VM_UNLIKELY(idxr.u.i < 0 || (uint64_t)idxr.u.i >= v->len)) {
                err_is_bounds = 1;
                err_idx_is_double = 0;
                err_idx_i = idxr.u.i;
                err_vec_len = v->len;
                goto fail_error;
            }
            pos = (size_t)idxr.u.i;
        } else if (idxr.tag == TOAD_REG_NUM) {
            double d = trunc(idxr.u.n);
            if (VM_UNLIKELY(!isfinite(d) || d < 0.0 || d >= (double)v->len)) {
                err_is_bounds = 1;
                err_idx_is_double = 1;
                err_idx_d = d;
                err_vec_len = v->len;
                goto fail_error;
            }
            pos = (size_t)d;
        } else {
            err_msg = "Invalid indexing: expected vector[number]";
            goto fail_error;
        }
        if (VM_UNLIKELY(valr.tag == TOAD_REG_UNSET)) goto fail_unset;
        v->data[pos] += vm_reg_to_double(&valr);
        VM_NEXT();
    }

    VM_CASE(MATH1) {
        const toad_reg_t *arg = &regs[VM_B(ins)];
        if (VM_LIKELY(arg->tag == TOAD_REG_INT || arg->tag == TOAD_REG_NUM)) {
            double x = arg->tag == TOAD_REG_INT ? (double)arg->u.i : arg->u.n;
            regs[VM_A(ins)] = vm_reg_num(vm_eval_math1(VM_C(ins), x));
        } else if (arg->tag == TOAD_REG_UNSET) {
            goto fail_unset;
        } else {
            int mid = VM_C(ins);
            regs[VM_A(ins)] = vm_reg_num(mid == TOAD_FAST_MATH_ABS ? 0.0 : vm_eval_math1(mid, 0.0));
        }
        VM_NEXT();
    }
    VM_CASE(MATH_MIN) {
        const toad_reg_t *lp = &regs[VM_B(ins)], *rp = &regs[VM_C(ins)];
        if (VM_UNLIKELY(lp->tag == TOAD_REG_UNSET || rp->tag == TOAD_REG_UNSET)) goto fail_unset;
        double dl = vm_reg_to_double(lp);
        double dr = vm_reg_to_double(rp);
        regs[VM_A(ins)] = vm_reg_num(dr < dl ? dr : dl);
        VM_NEXT();
    }
    VM_CASE(MATH_MAX) {
        const toad_reg_t *lp = &regs[VM_B(ins)], *rp = &regs[VM_C(ins)];
        if (VM_UNLIKELY(lp->tag == TOAD_REG_UNSET || rp->tag == TOAD_REG_UNSET)) goto fail_unset;
        double dl = vm_reg_to_double(lp);
        double dr = vm_reg_to_double(rp);
        regs[VM_A(ins)] = vm_reg_num(dr > dl ? dr : dl);
        VM_NEXT();
    }

    VM_CASE(GETFIELD_IC) {
        const toad_vm_field_binding_t *fb = &fields[VM_B(ins)];
        if (VM_UNLIKELY(!fb->slot_val)) goto slow_prop_get;
        if (VM_UNLIKELY(!vm_reg_from_value_ptr(fb->slot_val, &regs[VM_A(ins)]))) {
            err_msg = "Unexpected non-scalar field value";
            goto fail_error;
        }
        VM_NEXT();
    }

    VM_CASE(SETFIELD_IC) {
        uint8_t fidx = VM_A(ins);
        const toad_vm_field_binding_t *fb = &fields[fidx];
        const toad_reg_t *vp = &regs[VM_B(ins)];
        if (VM_UNLIKELY(vp->tag == TOAD_REG_UNSET)) goto fail_unset;
        if (VM_UNLIKELY(!fb->slot_val)) goto slow_prop_set;
        if (VM_UNLIKELY(vp->tag != TOAD_REG_NULL && !vm_reg_tag_matches_prim(fb->prim, vp->tag)))
            goto fail_setfield_type;
        vm_write_scalar_value(fb->slot_val, vp);
        if (*fb->entry_rev != UINT64_MAX) ++(*fb->entry_rev);
        if (VM_UNLIKELY(fb->is_cmeta_bool && fb->cmeta_bool_slot))
            *fb->cmeta_bool_slot = (vp->tag == TOAD_REG_BOOL && vp->u.b != 0);
        VM_NEXT();
    }

    VM_CASE(GETUPVAL) {
        const vm_upval_binding_t *uv = &cur_fn->upvals[VM_B(ins)];
        if (VM_UNLIKELY(!vm_reg_from_value_ptr(&uv->slot->value, &regs[VM_A(ins)]))) {
            err_msg = "Unexpected non-scalar captured value";
            goto fail_error;
        }
        VM_NEXT();
    }

    VM_CASE(SETUPVAL) {
        uint8_t uidx = VM_A(ins);
        const vm_upval_binding_t *uv = &cur_fn->upvals[uidx];
        const toad_reg_t *vp = &regs[VM_B(ins)];
        if (VM_UNLIKELY(vp->tag == TOAD_REG_UNSET)) goto fail_unset;
        if (VM_UNLIKELY(!vm_reg_tag_matches_prim(uv->prim, vp->tag))) {
            uint32_t err_pc = (uint32_t)(pc - cur_chunk->code - 1);
            const toad_node_t *site = vm_find_site(cur_chunk, err_pc);
            const toad_type_t *contract = uv->slot->contract;
            vm_sync_budgets(env, has_safe_point, loops_rem, nodes_rem);
            vm_unwind_safe_points(env, has_safe_point, call_stack, call_depth,
                                  entry_entered, entry_frame_bytes);
            vm_writeback_ext(root_chunk, env, ext_slots, init_vals, reg_stack);
            if (seq && seq->has_vec_out) toad_value_destroy(&seq->vec_out);
            if (contract) {
                toad_check_value(contract, vm_reg_to_value(*vp), env, site, uv->name);
            } else {
                throw_error(env, site, "Type error for '%s'", uv->name);
            }
            *out = toad_val_num(0.0);
            return 1;
        }
        vm_write_scalar_value(&uv->slot->value, vp);
        if (uv->slot->revision != UINT64_MAX) ++uv->slot->revision;
        VM_NEXT();
    }

    VM_CASE(CALL_VM) {
        uint8_t dst = VM_A(ins);
        uint8_t site_idx = VM_B(ins);
        uint8_t arg_base = VM_C(ins);
        uint8_t callee_id = cur_fn->call_map[site_idx];
        const vm_resolved_fn_t *callee_rf = &resolved[callee_id];
        const toad_bc_chunk_t *callee = callee_rf->chunk;
        uint8_t argc = callee->param_count;
        toad_reg_t *callee_regs = regs + cur_chunk->num_regs;
        size_t call_frame_bytes = 0;

        if (VM_UNLIKELY(recursion_rem == 0)) {
            if (!vm_slow_call_enter(env, callee, call_depth + (uint32_t)entry_is_func,
                                    &call_frame_bytes))
                goto fail_aborted;
        } else {
            --recursion_rem;
            if (VM_UNLIKELY(nodes_rem < callee->entry_nodes)) goto fail_node_limit;
            nodes_rem -= callee->entry_nodes;
        }

        if (VM_UNLIKELY(call_depth >= TOAD_VM_MAX_CALL_DEPTH ||
                        callee_regs + callee->num_regs > reg_stack_end)) {
            if (has_safe_point) {
                (void)env->safe_point(env->safe_point_user_data,
                                      TOAD_SAFE_POINT_FUNCTION_LEAVE, call_frame_bytes);
            } else {
                ++recursion_rem;
                nodes_rem += callee->entry_nodes;
            }
            toad_reg_t rr;
            uint32_t tmp_loops = loops_rem, tmp_nodes = nodes_rem;
            const char *tmp_err = NULL;
            int rc = vm_slow_call_fallback(
                callee_rf, argc, &regs[arg_base], cur_chunk->call_sites[site_idx].site,
                call_depth, entry_is_func, has_safe_point, &tmp_loops, &tmp_nodes,
                1, env, &rr, &tmp_err);
            loops_rem = tmp_loops;
            nodes_rem = tmp_nodes;
            if (rc == -1) goto fail_aborted;
            if (rc == -2) { err_msg = tmp_err; goto fail_error; }
            regs[dst] = rr;
            VM_NEXT();
        }

        if (VM_UNLIKELY(callee_rf->has_param_contracts)) {
            for (uint8_t p = 0; p < argc; ++p) {
                toad_reg_t av = regs[arg_base + p];
                if (VM_UNLIKELY(!vm_reg_matches_param(callee_rf, p, &av, env))) {
                    if (has_safe_point) {
                        (void)env->safe_point(env->safe_point_user_data,
                                              TOAD_SAFE_POINT_FUNCTION_LEAVE, call_frame_bytes);
                    }
                    vm_sync_budgets(env, has_safe_point, loops_rem, nodes_rem);
                    vm_unwind_safe_points(env, has_safe_point, call_stack, call_depth,
                                          entry_entered, entry_frame_bytes);
                    vm_writeback_ext(root_chunk, env, ext_slots, init_vals, reg_stack);
                    vm_report_call_param_error(
                        callee_rf, argc, &regs[arg_base], p,
                        cur_chunk->call_sites[site_idx].site, env);
                    *out = toad_val_num(0.0);
                    return 1;
                }
                callee_regs[p] = av;
            }
        } else if (VM_LIKELY(argc == 1)) {
            callee_regs[0] = regs[arg_base];
        } else {
            for (uint8_t p = 0; p < argc; ++p)
                callee_regs[p] = regs[arg_base + p];
        }

        call_stack[call_depth].pc = pc;
        call_stack[call_depth].regs = regs;
        call_stack[call_depth].frame_bytes = call_frame_bytes;
        call_stack[call_depth].fn_id = cur_fn_id;
        call_stack[call_depth].ret_dst = dst;
        ++call_depth;

        cur_fn_id = callee_id;
        cur_fn = callee_rf;
        cur_chunk = callee;
        regs = callee_regs;
        consts = callee->consts;
        fields = callee_rf->fields;
        pc = callee->code;
        VM_NEXT();
    }

    VM_CASE(MAP_GET_K) {
        const toad_reg_t *obj = &regs[VM_B(ins)];
        const toad_reg_t *key = &consts[VM_C(ins)];
        if (VM_LIKELY(obj->tag == TOAD_REG_MAP)) {
            const toad_value_t *slot = toad_map_storage_get_ptr(obj->u.p, (const char *)key->u.p);
            if (!slot) {
                regs[VM_A(ins)] = vm_reg_null();
            } else if (VM_UNLIKELY(!vm_reg_from_value_ro(slot, &regs[VM_A(ins)]))) {
                goto fail_nonscalar_bail;
            }
            VM_NEXT();
        }
        if (obj->tag == TOAD_REG_STR && key->aux == 6 &&
            memcmp(key->u.p, "length", 6) == 0) {
            regs[VM_A(ins)] = vm_reg_num((double)obj->aux);
            VM_NEXT();
        }
        goto fail_nonscalar_bail;
    }

    VM_CASE(MAP_INDEX) {
        const toad_reg_t *obj = &regs[VM_B(ins)];
        const toad_reg_t *key = &regs[VM_C(ins)];
        if (VM_LIKELY(obj->tag == TOAD_REG_MAP && key->tag == TOAD_REG_STR)) {
            const toad_value_t *slot;
            if (VM_LIKELY((key->flags & 3u) == 3u)) {
                slot = toad_map_storage_get_ptr(obj->u.p, (const char *)key->u.p);
            } else {
                if (key->aux > 0 && memchr(key->u.p, 0, key->aux) != NULL)
                    goto fail_nonscalar_bail;
                char kbuf[64];
                if (key->aux < sizeof(kbuf)) {
                    if (key->aux) memcpy(kbuf, key->u.p, key->aux);
                    kbuf[key->aux] = '\0';
                    slot = toad_map_storage_get_ptr(obj->u.p, kbuf);
                } else {
                    goto fail_nonscalar_bail;
                }
            }
            if (!slot) {
                regs[VM_A(ins)] = vm_reg_null();
            } else if (VM_UNLIKELY(!vm_reg_from_value_ro(slot, &regs[VM_A(ins)]))) {
                goto fail_nonscalar_bail;
            }
            VM_NEXT();
        }
        goto fail_nonscalar_bail;
    }

    VM_CASE(CHECK_NUM) {
        toad_reg_t r = regs[VM_A(ins)];
        if (VM_UNLIKELY(r.tag != TOAD_REG_INT && r.tag != TOAD_REG_NUM)) {
            err_msg = "Update requires a numeric binding";
            goto fail_error;
        }
        VM_NEXT();
    }
    VM_CASE(CHECK_EXT_TYPE) {
        uint8_t eidx = VM_B(ins);
        toad_reg_t r = regs[VM_A(ins)];
        if (VM_UNLIKELY(!vm_reg_matches_prim(ext_prim[eidx], r))) {
            uint32_t err_pc = (uint32_t)(pc - cur_chunk->code - 1);
            const toad_node_t *site = vm_find_site(cur_chunk, err_pc);
            const toad_type_t *contract = ext_slots[eidx] ? ext_slots[eidx]->contract : NULL;
            vm_sync_budgets(env, has_safe_point, loops_rem, nodes_rem);
            vm_unwind_safe_points(env, has_safe_point, call_stack, call_depth,
                                  entry_entered, entry_frame_bytes);
            vm_writeback_ext(root_chunk, env, ext_slots, init_vals, reg_stack);
            if (contract) {
                toad_check_value(contract, vm_reg_to_value(r), env, site,
                                 root_chunk->ext_vars[eidx].name);
            } else {
                throw_error(env, site, "Type error for '%s'", root_chunk->ext_vars[eidx].name);
            }
            *out = toad_val_num(0.0);
            return 1;
        }
        VM_NEXT();
    }
    VM_CASE(CHECK_PRIM) {
        toad_reg_t r = regs[VM_A(ins)];
        uint8_t prim = VM_B(ins);
        if (VM_UNLIKELY(!vm_reg_matches_prim(prim, r))) {
            err_msg = "Type error: value does not match binding type";
            goto fail_error;
        }
        VM_NEXT();
    }

    VM_CASE(YIELD) {
        goto fail_aborted;
    }

    VM_CASE(RETURN) {
        toad_reg_t ret_r = regs[VM_A(ins)];
        if (VM_UNLIKELY(cur_fn->ret_prim == VM_PRIM_VOID)) {
            ret_r = vm_reg_null();
        } else if (VM_UNLIKELY(cur_fn->ret_prim != VM_PRIM_ANY &&
                               !vm_reg_matches_prim(cur_fn->ret_prim, ret_r))) {
            vm_sync_budgets(env, has_safe_point, loops_rem, nodes_rem);
            vm_unwind_safe_points(env, has_safe_point, call_stack, call_depth,
                                  entry_entered, entry_frame_bytes);
            vm_writeback_ext(root_chunk, env, ext_slots, init_vals, reg_stack);
            if (seq && seq->has_vec_out) toad_value_destroy(&seq->vec_out);
            if (cur_chunk->ret_contract && !cur_chunk->is_generic) {
                toad_check_value(cur_chunk->ret_contract, vm_reg_to_value(ret_r),
                                 env, cur_chunk->root_node, "Return value");
            } else {
                throw_error(env, cur_chunk->root_node, "Type error for return value");
            }
            *out = toad_val_num(0.0);
            return 1;
        }
        if (call_depth > 0) {
            const vm_call_info_t *ci = &call_stack[--call_depth];
            if (VM_UNLIKELY(has_safe_point)) {
                if (env->safe_point(env->safe_point_user_data,
                                    TOAD_SAFE_POINT_FUNCTION_LEAVE, ci->frame_bytes) != 0) {
                    env->aborted = 1;
                    goto fail_aborted;
                }
            } else {
                ++recursion_rem;
            }
            cur_fn_id = ci->fn_id;
            cur_fn = &resolved[cur_fn_id];
            cur_chunk = cur_fn->chunk;
            regs = ci->regs;
            consts = cur_chunk->consts;
            fields = cur_fn->fields;
            pc = ci->pc;
            if (ci->ret_dst != 0xFF) regs[ci->ret_dst] = ret_r;
            VM_NEXT();
        }
        if (VM_UNLIKELY(seq != NULL)) {
            if (VM_UNLIKELY(seq->is_sort)) {
                int cmp;
                if (VM_LIKELY(ret_r.tag == TOAD_REG_INT)) {
                    cmp = (ret_r.u.i > 0) - (ret_r.u.i < 0);
                } else if (VM_LIKELY(ret_r.tag == TOAD_REG_NUM && isfinite(ret_r.u.n))) {
                    cmp = (ret_r.u.n > 0.0) - (ret_r.u.n < 0.0);
                } else {
                    vm_sync_budgets(env, has_safe_point, loops_rem, nodes_rem);
                    throw_error(env, seq->sort_obj_node, "Comparator must return a finite number");
                    *out = toad_val_num(0.0);
                    return 1;
                }
                seq->sort_next[seq->sort_i++] = (cmp <= 0)
                                                    ? seq->sort_indices[seq->sort_a++]
                                                    : seq->sort_indices[seq->sort_b++];
                while (1) {
                    if (seq->sort_a < seq->sort_mid && seq->sort_b < seq->sort_end)
                        break;
                    while (seq->sort_a < seq->sort_mid)
                        seq->sort_next[seq->sort_i++] = seq->sort_indices[seq->sort_a++];
                    while (seq->sort_b < seq->sort_end)
                        seq->sort_next[seq->sort_i++] = seq->sort_indices[seq->sort_b++];
                    seq->sort_base += 2 * seq->sort_width;
                    if (seq->sort_base >= seq->count) {
                        size_t *tmp = seq->sort_next;
                        seq->sort_next = seq->sort_indices;
                        seq->sort_indices = tmp;
                        seq->sort_width *= 2;
                        if (seq->sort_width >= seq->count) {
                            vm_sync_budgets(env, has_safe_point, loops_rem, nodes_rem);
                            *out = toad_val_num(0.0);
                            return 1;
                        }
                        seq->sort_base = 0;
                    }
                    seq->sort_mid = seq->sort_base + seq->sort_width < seq->count
                                        ? seq->sort_base + seq->sort_width
                                        : seq->count;
                    seq->sort_end = seq->sort_mid + seq->sort_width < seq->count
                                        ? seq->sort_mid + seq->sort_width
                                        : seq->count;
                    seq->sort_a = seq->sort_base;
                    seq->sort_b = seq->sort_mid;
                    seq->sort_i = seq->sort_base;
                }
                if (VM_UNLIKELY(loops_rem == 0)) {
                    env->aborted = 1;
                    snprintf(env->error_msg, sizeof(env->error_msg), "Loop iteration limit exceeded");
                    goto fail_aborted;
                }
                --loops_rem;
                if (VM_UNLIKELY(nodes_rem < cur_chunk->entry_nodes)) goto fail_node_limit;
                nodes_rem -= cur_chunk->entry_nodes;
                uint8_t pc_cnt = cur_chunk->param_count;
                if (pc_cnt >= 1) regs[0] = seq->src_regs[seq->sort_indices[seq->sort_a]];
                if (pc_cnt >= 2) regs[1] = seq->src_regs[seq->sort_indices[seq->sort_b]];
                if (VM_UNLIKELY(cur_fn->has_param_contracts)) {
                    for (uint8_t p = 0; p < pc_cnt; ++p) {
                        if (VM_UNLIKELY(!vm_reg_matches_param(cur_fn, p, &regs[p], env))) {
                            vm_sync_budgets(env, has_safe_point, loops_rem, nodes_rem);
                            vm_report_call_param_error(cur_fn, pc_cnt, regs, p, seq->site, env);
                            *out = toad_val_num(0.0);
                            return 1;
                        }
                    }
                }
                pc = cur_chunk->code;
                VM_NEXT();
            }
            if (VM_UNLIKELY(seq->out_prim != VM_PRIM_ANY &&
                            !vm_reg_matches_prim(seq->out_prim, ret_r))) {
                vm_sync_budgets(env, has_safe_point, loops_rem, nodes_rem);
                if (seq->has_vec_out) toad_value_destroy(&seq->vec_out);
                toad_check_value(seq->contract->result, vm_reg_to_value(ret_r),
                                 env, seq->site,
                                 seq->is_reduce ? "Accumulator" : "Array callback result");
                *out = toad_val_num(0.0);
                return 1;
            }
            switch (seq->op) {
                case TOAD_SEQ_FILTER:
                    if (vm_reg_truthy(&ret_r))
                        seq->dst_data[seq->dst_len++] = seq->src_data[seq->cur_i];
                    break;
                case TOAD_SEQ_MAP:
                    if (VM_LIKELY(ret_r.tag == TOAD_REG_NUM)) {
                        seq->dst_data[seq->dst_len++] = ret_r.u.n;
                    } else if (VM_LIKELY(seq->pack_int && ret_r.tag == TOAD_REG_INT &&
                                         ret_r.u.i >= -INT64_C(9007199254740991) &&
                                         ret_r.u.i <= INT64_C(9007199254740991))) {
                        seq->dst_data[seq->dst_len++] = (double)ret_r.u.i;
                    } else {
                        /* Non-numeric or unpacked integer map result triggers vector->list
                         * promotion; pure callback has no side effects, so fall back cleanly. */
                        toad_value_destroy(&seq->vec_out);
                        return 0;
                    }
                    break;
                case TOAD_SEQ_REDUCE:
                case TOAD_SEQ_REDUCE_RIGHT:
                    seq->acc = ret_r;
                    break;
                case TOAD_SEQ_EVERY:
                    if (!vm_reg_truthy(&ret_r)) {
                        vm_sync_budgets(env, has_safe_point, loops_rem, nodes_rem);
                        *out = toad_val_bool(0);
                        return 1;
                    }
                    break;
                case TOAD_SEQ_SOME:
                    if (vm_reg_truthy(&ret_r)) {
                        vm_sync_budgets(env, has_safe_point, loops_rem, nodes_rem);
                        *out = toad_val_bool(1);
                        return 1;
                    }
                    break;
                case TOAD_SEQ_FIND:
                case TOAD_SEQ_FIND_LAST:
                    if (vm_reg_truthy(&ret_r)) {
                        vm_sync_budgets(env, has_safe_point, loops_rem, nodes_rem);
                        *out = toad_val_num(seq->src_data[seq->cur_i]);
                        return 1;
                    }
                    break;
                case TOAD_SEQ_FIND_INDEX:
                case TOAD_SEQ_FIND_LAST_INDEX:
                    if (vm_reg_truthy(&ret_r)) {
                        vm_sync_budgets(env, has_safe_point, loops_rem, nodes_rem);
                        *out = toad_val_int((int64_t)seq->cur_i);
                        return 1;
                    }
                    break;
                default:
                    break;
            }
            ++seq->step;
            if (VM_UNLIKELY(seq->step >= seq->count)) {
                vm_sync_budgets(env, has_safe_point, loops_rem, nodes_rem);
                if (seq->has_vec_out) {
                    seq->vec_out.data.vector.size = seq->dst_len;
                    mem_set_used(seq->vec_out.storage, seq->dst_len * sizeof(double));
                    *out = seq->vec_out;
                } else if (seq->is_reduce) {
                    *out = seq->acc.tag >= TOAD_REG_MAP
                               ? toad_value_clone_to_env(vm_reg_to_value(seq->acc), env)
                               : vm_reg_to_value(seq->acc);
                } else if (seq->op == TOAD_SEQ_EVERY) {
                    *out = toad_val_bool(1);
                } else if (seq->op == TOAD_SEQ_SOME) {
                    *out = toad_val_bool(0);
                } else if (seq->op == TOAD_SEQ_FIND_INDEX ||
                           seq->op == TOAD_SEQ_FIND_LAST_INDEX) {
                    *out = toad_val_int(-1);
                } else {
                    *out = (toad_value_t){.type = TOAD_VAL_NULL};
                }
                return 1;
            }
            if (VM_UNLIKELY(loops_rem == 0)) {
                env->aborted = 1;
                snprintf(env->error_msg, sizeof(env->error_msg), "Loop iteration limit exceeded");
                goto fail_aborted;
            }
            --loops_rem;
            if (VM_UNLIKELY(nodes_rem < cur_chunk->entry_nodes)) goto fail_node_limit;
            nodes_rem -= cur_chunk->entry_nodes;
            size_t next_i = seq->backwards ? (seq->count - 1 - seq->step) : seq->step;
            seq->cur_i = next_i;
            toad_reg_t next_elem = seq->src_regs ? seq->src_regs[next_i]
                                                 : vm_reg_num(seq->src_data[next_i]);
            uint8_t pc_cnt = cur_chunk->param_count;
            if (seq->is_reduce) {
                if (pc_cnt >= 1) regs[0] = seq->acc;
                if (pc_cnt >= 2) regs[1] = next_elem;
                if (pc_cnt >= 3) regs[2] = vm_reg_int((int64_t)next_i);
            } else {
                if (pc_cnt >= 1) regs[0] = next_elem;
                if (pc_cnt >= 2) regs[1] = vm_reg_int((int64_t)next_i);
            }
            if (VM_UNLIKELY(cur_fn->has_param_contracts)) {
                for (uint8_t p = 0; p < pc_cnt; ++p) {
                    if (VM_UNLIKELY(!vm_reg_matches_param(cur_fn, p, &regs[p], env))) {
                        vm_sync_budgets(env, has_safe_point, loops_rem, nodes_rem);
                        if (seq->has_vec_out) toad_value_destroy(&seq->vec_out);
                        vm_report_call_param_error(cur_fn, pc_cnt, regs, p, seq->site, env);
                        *out = toad_val_num(0.0);
                        return 1;
                    }
                }
            }
            pc = cur_chunk->code;
            VM_NEXT();
        }
        toad_value_t ret = ret_r.tag >= TOAD_REG_MAP
                               ? toad_value_clone_to_env(vm_reg_to_value(ret_r), env)
                               : vm_reg_to_value(ret_r);
        vm_sync_budgets(env, has_safe_point, loops_rem, nodes_rem);
        if (entry_entered) {
            if (env->safe_point(env->safe_point_user_data,
                                TOAD_SAFE_POINT_FUNCTION_LEAVE, entry_frame_bytes) != 0) {
                env->aborted = 1;
                toad_value_destroy(&ret);
                *out = toad_val_num(0.0);
                return 1;
            }
        }
        if (!entry_is_func) {
            vm_writeback_ext(root_chunk, env, ext_slots, init_vals, reg_stack);
            env->return_value = ret;
            env->flow = toad_FLOW_RETURN;
        }
        *out = ret;
        return 1;
    }

    VM_CASE(HALT) {
        toad_reg_t hr = regs[VM_A(ins)];
        toad_value_t ret = hr.tag >= TOAD_REG_MAP
                               ? toad_value_clone_to_env(vm_reg_to_value(hr), env)
                               : vm_reg_to_value(hr);
        vm_sync_budgets(env, has_safe_point, loops_rem, nodes_rem);
        vm_writeback_ext(root_chunk, env, ext_slots, init_vals, reg_stack);
        *out = ret;
        return 1;
    }

    VM_DISPATCH_END()

fail_setfield_type: {
    uint8_t fidx = VM_A(ins);
    toad_reg_t val = regs[VM_B(ins)];
    uint32_t err_pc = (uint32_t)(pc - cur_chunk->code - 1);
    const toad_node_t *site = vm_find_site(cur_chunk, err_pc);
    toad_instance_t *target_inst = cur_fn->field_instances[fidx];
    const char *fname = cur_chunk->field_sites[fidx].member;
    vm_sync_budgets(env, has_safe_point, loops_rem, nodes_rem);
    vm_unwind_safe_points(env, has_safe_point, call_stack, call_depth,
                          entry_entered, entry_frame_bytes);
    vm_writeback_ext(root_chunk, env, ext_slots, init_vals, reg_stack);
    vm_report_setfield_error(target_inst, fname, val, site, env);
    *out = toad_val_num(0.0);
    return 1;
}

slow_prop_get:
slow_prop_set: {
    int is_set = (VM_OP(ins) == VM_OP_SETFIELD_IC);
    uint8_t fidx = is_set ? VM_A(ins) : VM_B(ins);
    uint8_t dst = is_set ? 0xFF : VM_A(ins);
    uint8_t callee_id = is_set ? cur_fn->prop_setters[fidx] : cur_fn->prop_getters[fidx];
    const vm_resolved_fn_t *callee_rf = &resolved[callee_id];
    const toad_bc_chunk_t *callee = callee_rf->chunk;
    toad_reg_t *callee_regs = regs + cur_chunk->num_regs;
    size_t call_frame_bytes = 0;

    if (VM_UNLIKELY(recursion_rem == 0)) {
        if (!vm_slow_call_enter(env, callee, call_depth + (uint32_t)entry_is_func,
                                &call_frame_bytes))
            goto fail_aborted;
    } else {
        --recursion_rem;
        if (VM_UNLIKELY(nodes_rem < callee->entry_nodes)) goto fail_node_limit;
        nodes_rem -= callee->entry_nodes;
    }

    if (VM_UNLIKELY(call_depth >= TOAD_VM_MAX_CALL_DEPTH ||
                    callee_regs + callee->num_regs > reg_stack_end)) {
        if (has_safe_point) {
            (void)env->safe_point(env->safe_point_user_data,
                                  TOAD_SAFE_POINT_FUNCTION_LEAVE, call_frame_bytes);
        } else {
            ++recursion_rem;
            nodes_rem += callee->entry_nodes;
        }
        toad_reg_t rr;
        uint32_t tmp_loops = loops_rem, tmp_nodes = nodes_rem;
        const char *tmp_err = NULL;
        int rc = vm_slow_call_fallback(
            callee_rf, is_set ? 1u : 0u, is_set ? &regs[VM_B(ins)] : NULL,
            cur_chunk->field_sites[fidx].site,
            call_depth, entry_is_func, has_safe_point, &tmp_loops, &tmp_nodes,
            !is_set, env, &rr, &tmp_err);
        loops_rem = tmp_loops;
        nodes_rem = tmp_nodes;
        if (rc == -1) goto fail_aborted;
        if (rc == -2) { err_msg = tmp_err; goto fail_error; }
        if (!is_set) regs[dst] = rr;
        VM_NEXT();
    }

    if (is_set) {
        toad_reg_t av = regs[VM_B(ins)];
        if (VM_UNLIKELY(callee_rf->has_param_contracts &&
                        !vm_reg_matches_prim(callee_rf->param_prims[0], av))) {
            if (has_safe_point) {
                (void)env->safe_point(env->safe_point_user_data,
                                      TOAD_SAFE_POINT_FUNCTION_LEAVE, call_frame_bytes);
            }
            vm_sync_budgets(env, has_safe_point, loops_rem, nodes_rem);
            vm_unwind_safe_points(env, has_safe_point, call_stack, call_depth,
                                  entry_entered, entry_frame_bytes);
            vm_writeback_ext(root_chunk, env, ext_slots, init_vals, reg_stack);
            vm_report_call_param_error(
                callee_rf, 1u, &regs[VM_B(ins)], 0,
                cur_chunk->field_sites[fidx].site, env);
            *out = toad_val_num(0.0);
            return 1;
        }
        callee_regs[0] = av;
    }

    call_stack[call_depth].pc = pc;
    call_stack[call_depth].regs = regs;
    call_stack[call_depth].frame_bytes = call_frame_bytes;
    call_stack[call_depth].fn_id = cur_fn_id;
    call_stack[call_depth].ret_dst = dst;
    ++call_depth;

    cur_fn_id = callee_id;
    cur_fn = callee_rf;
    cur_chunk = callee;
    regs = callee_regs;
    consts = callee->consts;
    fields = callee_rf->fields;
    pc = callee->code;
    VM_NEXT();
}

fail_node_limit:
    vm_sync_budgets(env, has_safe_point, loops_rem, nodes_rem);
    vm_unwind_safe_points(env, has_safe_point, call_stack, call_depth,
                          entry_entered, entry_frame_bytes);
    env->curr_nodes = env->max_nodes;
    env->aborted = 1;
    snprintf(env->error_msg, sizeof(env->error_msg), "Node limit exceeded");
    vm_writeback_ext(root_chunk, env, ext_slots, init_vals, reg_stack);
    if (seq && seq->has_vec_out) toad_value_destroy(&seq->vec_out);
    *out = toad_val_num(0.0);
    return 1;

fail_aborted:
    vm_sync_budgets(env, has_safe_point, loops_rem, nodes_rem);
    vm_unwind_safe_points(env, has_safe_point, call_stack, call_depth,
                          entry_entered, entry_frame_bytes);
    vm_writeback_ext(root_chunk, env, ext_slots, init_vals, reg_stack);
    if (seq && seq->has_vec_out) toad_value_destroy(&seq->vec_out);
    *out = toad_val_num(0.0);
    return 1;

fail_nonscalar_bail:
    if (root_chunk->num_vecs == 0 && root_chunk->num_objs == 0 &&
        upval_used == 0 && for_of == NULL && !has_safe_point &&
        (seq == NULL || root_chunk->num_ext == 0)) {
        if (seq && seq->has_vec_out) toad_value_destroy(&seq->vec_out);
        return 0;
    }
    err_msg = "Type error: invalid non-scalar operand";
    goto fail_error;

fail_unset:
    err_msg = "Undefined variable";
    /* fall through */

fail_error: {
    uint32_t err_pc = (uint32_t)(pc - cur_chunk->code - 1);
    const toad_node_t *site = vm_find_site(cur_chunk, err_pc);
    vm_sync_budgets(env, has_safe_point, loops_rem, nodes_rem);
    vm_unwind_safe_points(env, has_safe_point, call_stack, call_depth,
                          entry_entered, entry_frame_bytes);
    vm_writeback_ext(root_chunk, env, ext_slots, init_vals, reg_stack);
    if (seq && seq->has_vec_out) toad_value_destroy(&seq->vec_out);
    if (err_is_bounds) {
        if (err_idx_is_double) {
            throw_error(env, site, "Array index %.17g out of bounds [0, %zu)",
                        err_idx_d, err_vec_len);
        } else {
            throw_error(env, site, "Array index %lld out of bounds [0, %zu)",
                        (long long)err_idx_i, err_vec_len);
        }
    } else {
        throw_error(env, site, "%s", err_msg ? err_msg : "VM runtime error");
    }
    *out = toad_val_num(0.0);
    return 1;
}
}

static int vm_run_engine(const toad_bc_chunk_t *root_chunk, toad_func_t *root_func,
                         toad_instance_t *root_instance,
                         const toad_type_t *root_site_type_args,
                         int entry_is_func, size_t entry_argc, const toad_value_t *entry_args,
                         vm_seq_batch_t *seq, vm_for_of_state_t *for_of,
                         toad_env_t *env, toad_value_t *out) {
    toad_env_t *root_env = env;
    while (root_env->parent) root_env = root_env->parent;
    toad_var_table_t *rvars = (toad_var_table_t *)root_env->vars;

    vm_exec_scratch_t *sc = NULL;
    int owned_scratch = 0;
    if (rvars) {
        sc = (vm_exec_scratch_t *)rvars->vm_scratch;
        if (!sc) {
            sc = (vm_exec_scratch_t *)malloc(sizeof(*sc));
            if (!sc) return 0;
            sc->in_use = 0;
            rvars->vm_scratch = sc;
        }
    }
    if (!sc || sc->in_use) {
        sc = (vm_exec_scratch_t *)malloc(sizeof(*sc));
        if (!sc) return 0;
        owned_scratch = 1;
    }
    sc->in_use = 1;

    toad_vm_ephemeral_chunk_t *closure_pool = NULL;
    int rc = vm_run_engine_inner(root_chunk, root_func, root_instance, root_site_type_args,
                                 entry_is_func, entry_argc, entry_args,
                                 seq, for_of, sc, &closure_pool, env, out);
    if (VM_UNLIKELY(closure_pool != NULL)) free(closure_pool);
    if (VM_UNLIKELY(owned_scratch)) free(sc);
    else sc->in_use = 0;
    return rc;
}

int toad_vm_exec_loop(const toad_bc_chunk_t *chunk, toad_env_t *env, toad_value_t *out) {
#if !TOAD_VM_ENABLED
    (void)chunk; (void)env; (void)out;
    return 0;
#else
    if (!chunk || !env || !g_toad_vm_enabled || env->aborted || env->flow != toad_FLOW_NORMAL)
        return 0;
    return vm_run_engine(chunk, NULL, NULL, NULL, 0, 0, NULL, NULL, NULL, env, out);
#endif
}

int toad_vm_exec_for_of(const toad_bc_chunk_t *chunk, toad_value_t *collection,
                        toad_env_t *env, toad_value_t *out) {
#if !TOAD_VM_ENABLED
    (void)chunk; (void)collection; (void)env; (void)out;
    return 0;
#else
    if (!chunk || !chunk->is_for_of || !collection || !env || !out ||
        !g_toad_vm_enabled || env->aborted || env->flow != toad_FLOW_NORMAL)
        return 0;

    vm_for_of_state_t state;
    memset(&state, 0, sizeof(state));

    if (collection->type == TOAD_VAL_COROUTINE) {
        toad_coroutine_t *g = collection->data.coroutine.coro;
        if (!g || eval_generator_is_async(g) || g->state == TOAD_CORO_RUNNING ||
            env->curr_recursion >= env->max_recursion)
            return 0;
        toad_vm_coro_state_t *vcoro = toad_generator_vm_coro(g);
        if (g->state != TOAD_CORO_DONE && !vcoro) return 0;
        if (!eval_preserve_borrowed(collection, env)) return 0;
        g = collection->data.coroutine.coro;
        state.is_vec = 0;
        state.gen = g;
        state.vcoro = vcoro;
        state.gcontract = toad_generator_contract(g);
        state.exhausted = (g->state == TOAD_CORO_DONE);
        state.fast_gen = (!state.exhausted && vcoro && !env->safe_point &&
                          vcoro->chunk->num_ext == 0 && vcoro->chunk->num_try == 0 &&
                          vcoro->chunk->num_awaits == 0);
    } else if (collection->type == TOAD_VAL_VECTOR) {
        if (!eval_preserve_borrowed(collection, env)) return 0;
        state.is_vec = 1;
        state.vec_data = collection->data.vector.data;
        state.vec_len = collection->data.vector.size;
        state.vec_idx = 0;
        state.exhausted = (state.vec_len == 0);
    } else {
        return 0;
    }

    int handled = vm_run_engine(chunk, NULL, NULL, NULL, 0, 0, NULL, NULL, &state, env, out);
    if (!handled) return 0;

    toad_iterator_t close_it;
    memset(&close_it, 0, sizeof(close_it));
    close_it.collection = *collection;
    close_it.values = 1;
    close_it.exhausted = state.exhausted;
    *collection = (toad_value_t){.type = TOAD_VAL_NULL};
    eval_iterator_close(&close_it, env);
    return 1;
#endif
}

int toad_vm_exec_func(const toad_bc_chunk_t *chunk, toad_func_t *func,
                      toad_instance_t *receiver,
                      const toad_type_t *site_type_args,
                      size_t argc, const toad_value_t *args,
                      toad_env_t *caller_env, toad_value_t *out) {
#if !TOAD_VM_ENABLED
    (void)chunk; (void)func; (void)receiver; (void)site_type_args;
    (void)argc; (void)args; (void)caller_env; (void)out;
    return 0;
#else
    if (!chunk || !chunk->is_func || chunk->is_generator || !func || !caller_env ||
        !g_toad_vm_enabled || caller_env->aborted || caller_env->flow != toad_FLOW_NORMAL ||
        caller_env->exec_script_body)
        return 0;
    if (chunk->is_generic && !site_type_args && !receiver)
        return 0;
    if (chunk->is_method ? (!receiver || !func->owner_class || func->is_static_method)
                         : (receiver != NULL))
        return 0;
    return vm_run_engine(chunk, func, receiver, site_type_args, 1, argc, args, NULL, NULL, caller_env, out);
#endif
}

int toad_vm_exec_vector_seq(toad_sequence_op_t op, toad_value_t source,
                            toad_value_t callback, size_t arity,
                            int has_init, toad_value_t init_val, int pack,
                            const toad_type_t *contract, const toad_node_t *site,
                            toad_env_t *env, toad_value_t *out) {
#if !TOAD_VM_ENABLED
    (void)op; (void)source; (void)callback; (void)arity; (void)has_init;
    (void)init_val; (void)pack; (void)contract; (void)site; (void)env; (void)out;
    return 0;
#else
    if (!g_toad_vm_enabled || !env || env->aborted || env->flow != toad_FLOW_NORMAL ||
        env->safe_point || env->exec_script_body ||
        callback.type != TOAD_VAL_FUNCTION ||
        (callback.flags & TOAD_FUNC_FLAG_PROMISE_SETTLER) ||
        callback.data.function.owner_class != NULL)
        return 0;

    int is_list = (source.type == TOAD_VAL_LIST);
    if (!is_list && source.type != TOAD_VAL_VECTOR) return 0;
    size_t count = is_list ? source.data.list.count : source.data.vector.size;
    if (count == 0) return 0;

    int is_reduce = (op == TOAD_SEQ_REDUCE || op == TOAD_SEQ_REDUCE_RIGHT);
    int backwards = (op == TOAD_SEQ_REDUCE_RIGHT || op == TOAD_SEQ_FIND_LAST ||
                     op == TOAD_SEQ_FIND_LAST_INDEX);
    if (is_list) {
        if (op != TOAD_SEQ_MAP && !is_reduce &&
            op != TOAD_SEQ_EVERY && op != TOAD_SEQ_SOME &&
            op != TOAD_SEQ_FIND_INDEX && op != TOAD_SEQ_FIND_LAST_INDEX &&
            op != TOAD_SEQ_FOREACH)
            return 0;
    } else {
        if (op != TOAD_SEQ_FILTER && op != TOAD_SEQ_MAP && !is_reduce &&
            op != TOAD_SEQ_EVERY && op != TOAD_SEQ_SOME &&
            op != TOAD_SEQ_FIND && op != TOAD_SEQ_FIND_LAST &&
            op != TOAD_SEQ_FIND_INDEX && op != TOAD_SEQ_FIND_LAST_INDEX &&
            op != TOAD_SEQ_FOREACH)
            return 0;
        if (op == TOAD_SEQ_MAP && !pack) return 0;
    }

    size_t param_count = toad_func_arg_count(callback);
    if (param_count > arity || param_count > (is_reduce ? 3u : 2u)) return 0;

    uint8_t out_prim = VM_PRIM_ANY;
    if (contract) {
        if (!vm_classify_prim_contract(contract->result, &out_prim)) return 0;
        if (out_prim == VM_PRIM_INT) return 0;
    }

    const toad_node_t *body = callback.data.function.body;
    if (!body) return 0;

    toad_vm_ephemeral_chunk_t eph;
    const toad_bc_chunk_t *chunk = NULL;
    if (body->type == TOAD_NODE_BLOCK && body->data.block.bytecode &&
        body->data.block.bytecode->is_func && !body->data.block.bytecode->is_method &&
        body->data.block.bytecode->param_count == param_count) {
        chunk = body->data.block.bytecode;
    } else {
        if (!toad_vm_compile_ephemeral_func(&eph, body, callback.data.function.arg_params,
                                            param_count, 1))
            return 0;
        chunk = &eph.chunk;
    }
    if (chunk->num_calls > 0 || chunk->num_vecs > 0 ||
        chunk->num_objs > 0 || chunk->num_fields > 0)
        return 0;
    if (chunk->is_generic && (!site || !site->type_args))
        return 0;
    if (op == TOAD_SEQ_MAP) {
        for (uint8_t u = 0; u < chunk->num_ext; ++u)
            if (chunk->ext_vars[u].is_written) return 0;
    }

    toad_reg_t stack_regs[128];
    toad_reg_t *heap_regs = NULL;
    const toad_reg_t *src_regs = NULL;
    const double *src = is_list ? NULL : source.data.vector.data;
    if (is_list) {
        toad_reg_t *buf = count <= 128 ? stack_regs
                                       : (heap_regs = (toad_reg_t *)malloc(count * sizeof(toad_reg_t)));
        if (!buf) return 0;
        const toad_value_t *items = source.data.list.items;
        for (size_t i = 0; i < count; ++i) {
            if (!vm_reg_from_value_ro(&items[i], &buf[i])) {
                free(heap_regs);
                return 0;
            }
        }
        src_regs = buf;
    }

    size_t first = 0;
    toad_reg_t acc = vm_reg_null();
    if (is_reduce) {
        if (has_init) {
            if (!vm_reg_from_value_ro(&init_val, &acc)) {
                free(heap_regs);
                return 0;
            }
        } else {
            size_t idx0 = backwards ? count - 1 : 0;
            acc = is_list ? src_regs[idx0] : vm_reg_num(src[idx0]);
            first = 1;
            if (first >= count) {
                *out = acc.tag >= TOAD_REG_MAP
                           ? toad_value_clone_to_env(vm_reg_to_value(acc), env)
                           : vm_reg_to_value(acc);
                free(heap_regs);
                return 1;
            }
        }
    }

    size_t first_i = backwards ? (count - 1 - first) : first;
    toad_value_t first_args[3];
    toad_value_t first_elem = is_list ? vm_reg_to_value(src_regs[first_i]) : toad_val_num(src[first_i]);
    if (is_reduce) {
        first_args[0] = vm_reg_to_value(acc);
        first_args[1] = first_elem;
        first_args[2] = toad_val_int((int64_t)first_i);
    } else {
        first_args[0] = first_elem;
        first_args[1] = toad_val_int((int64_t)first_i);
    }

    vm_seq_batch_t seq;
    memset(&seq, 0, sizeof(seq));
    seq.op = op;
    seq.src_data = src;
    seq.src_regs = src_regs;
    seq.count = count;
    seq.step = first;
    seq.cur_i = first_i;
    seq.acc = acc;
    seq.contract = contract;
    seq.site = site;
    seq.out_prim = out_prim;
    seq.is_reduce = (uint8_t)is_reduce;
    seq.backwards = (uint8_t)backwards;
    seq.pack_int = (uint8_t)(pack != 0);
    if (op == TOAD_SEQ_FILTER || op == TOAD_SEQ_MAP) {
        if (toad_alloc_vector(&env->arena, 0, count, &seq.vec_out) != 0) {
            free(heap_regs);
            return 0;
        }
        seq.dst_data = seq.vec_out.data.vector.data;
        seq.dst_len = 0;
        seq.has_vec_out = 1;
    }

    toad_func_t fake_func;
    memset(&fake_func, 0, sizeof(fake_func));
    fake_func.name = "<callback>";
    fake_func.is_script = 1;
    fake_func.closure_env = callback.data.function.closure_env;
    fake_func.data.script.arg_params = callback.data.function.arg_params;
    fake_func.data.script.arg_count = param_count;
    fake_func.data.script.body = (toad_node_t *)body;

    int handled = vm_run_engine(chunk, &fake_func, NULL, site ? site->type_args : NULL,
                                1, param_count, first_args, &seq, NULL, env, out);
    free(heap_regs);
    if (!handled) {
        if (seq.has_vec_out) toad_value_destroy(&seq.vec_out);
        return 0;
    }
    return 1;
#endif
}

int toad_vm_exec_sort_indices(toad_value_t source, toad_value_t comparator,
                              size_t arity, size_t count, size_t *buffer,
                              size_t **out_indices, const toad_node_t *obj_node,
                              const toad_node_t *site, toad_env_t *env) {
#if !TOAD_VM_ENABLED
    (void)source; (void)comparator; (void)arity; (void)count; (void)buffer;
    (void)out_indices; (void)obj_node; (void)site; (void)env;
    return 0;
#else
    if (!g_toad_vm_enabled || !env || env->aborted || env->flow != toad_FLOW_NORMAL ||
        env->safe_point || env->exec_script_body || count < 2 || !buffer || !out_indices ||
        comparator.type != TOAD_VAL_FUNCTION ||
        (comparator.flags & TOAD_FUNC_FLAG_PROMISE_SETTLER) ||
        comparator.data.function.owner_class != NULL ||
        env->curr_loop_iterations >= env->max_loop_iterations)
        return 0;

    int is_list = (source.type == TOAD_VAL_LIST);
    if (!is_list && source.type != TOAD_VAL_VECTOR) return 0;

    size_t param_count = toad_func_arg_count(comparator);
    if (param_count > arity || param_count > 2u) return 0;

    const toad_node_t *body = comparator.data.function.body;
    if (!body) return 0;

    toad_vm_ephemeral_chunk_t eph;
    const toad_bc_chunk_t *chunk = NULL;
    if (body->type == TOAD_NODE_BLOCK && body->data.block.bytecode &&
        body->data.block.bytecode->is_func && !body->data.block.bytecode->is_method &&
        body->data.block.bytecode->param_count == param_count) {
        chunk = body->data.block.bytecode;
    } else {
        if (!toad_vm_compile_ephemeral_func(&eph, body, comparator.data.function.arg_params,
                                            param_count, 1))
            return 0;
        chunk = &eph.chunk;
    }
    if (chunk->num_calls > 0 || chunk->num_vecs > 0 ||
        chunk->num_objs > 0 || chunk->num_fields > 0 || chunk->num_ext > 0)
        return 0;
    if (chunk->is_generic && (!site || !site->type_args))
        return 0;

    toad_reg_t stack_regs[128];
    toad_reg_t *heap_regs = NULL;
    toad_reg_t *buf = count <= 128 ? stack_regs
                                   : (heap_regs = (toad_reg_t *)malloc(count * sizeof(toad_reg_t)));
    if (!buf) return 0;
    if (is_list) {
        const toad_value_t *items = source.data.list.items;
        for (size_t i = 0; i < count; ++i) {
            if (!vm_reg_from_value_ro(&items[i], &buf[i])) {
                free(heap_regs);
                return 0;
            }
        }
    } else {
        const double *vec = source.data.vector.data;
        for (size_t i = 0; i < count; ++i) buf[i] = vm_reg_num(vec[i]);
    }

    for (size_t i = 0; i < count; ++i) buffer[i] = i;

    vm_seq_batch_t seq;
    memset(&seq, 0, sizeof(seq));
    seq.src_regs = buf;
    seq.count = count;
    seq.site = site;
    seq.sort_obj_node = obj_node;
    seq.sort_indices = buffer;
    seq.sort_next = buffer + count;
    seq.sort_width = 1;
    seq.sort_base = 0;
    seq.sort_mid = 1;
    seq.sort_end = count < 2 ? count : 2;
    seq.sort_a = 0;
    seq.sort_b = 1;
    seq.sort_i = 0;
    seq.is_sort = 1;

    toad_value_t first_args[2];
    first_args[0] = vm_reg_to_value(buf[0]);
    first_args[1] = vm_reg_to_value(buf[1]);

    toad_func_t fake_func;
    memset(&fake_func, 0, sizeof(fake_func));
    fake_func.name = "<comparator>";
    fake_func.is_script = 1;
    fake_func.closure_env = comparator.data.function.closure_env;
    fake_func.data.script.arg_params = comparator.data.function.arg_params;
    fake_func.data.script.arg_count = param_count;
    fake_func.data.script.body = (toad_node_t *)body;

    ++env->curr_loop_iterations;
    toad_value_t dummy = {.type = TOAD_VAL_NULL};
    int handled = vm_run_engine(chunk, &fake_func, NULL, site ? site->type_args : NULL,
                                1, param_count, first_args, &seq, NULL, env, &dummy);
    toad_value_destroy(&dummy);
    free(heap_regs);
    if (!handled) {
        --env->curr_loop_iterations;
        return 0;
    }
    *out_indices = seq.sort_indices;
    return 1;
#endif
}

/* ========================================================================
 * Stackless Micro-VM Coroutine State & Fast Dispatch (S3 + S5a)
 * ======================================================================== */

static inline int vm_coro_is_awaitable(toad_value_t value) {
    return value.type == TOAD_VAL_ENUM &&
           (vstr_eq(toad_enum_type_name(value), vstr_from_cstr(TOAD_ASYNC_HANDLE_TYPE)) ||
            vstr_eq(toad_enum_type_name(value), vstr_from_cstr("WorkerHandle")));
}

static inline int vm_coro_is_scalar_type(toad_value_type_t t) {
    return t == TOAD_VAL_INTEGER || t == TOAD_VAL_NUMBER ||
           t == TOAD_VAL_BOOL || t == TOAD_VAL_NULL;
}

static int vm_coro_bind_upvals(const toad_bc_chunk_t *chunk, toad_env_t *frame,
                               vm_upval_binding_t *upvals, int check_scalar_now) {
    for (uint8_t u = 0; u < chunk->num_ext; ++u) {
        const toad_vm_ext_var_t *ev = &chunk->ext_vars[u];
        toad_var_entry_t *raw = toad_env_find_binding(frame, ev->name, NULL);
        toad_var_entry_t *slot = raw ? toad_binding_slot(raw) : NULL;
        if (!slot || slot->uninitialized) return 0;
        if (check_scalar_now) {
            toad_reg_t dummy;
            if (!vm_reg_from_value_ptr(&slot->value, &dummy)) return 0;
        }
        uint8_t uprim = VM_PRIM_ANY;
        if (ev->is_written) {
            if (slot->is_constant || slot->is_borrowed) return 0;
            if (!vm_classify_prim_contract(slot->contract, &uprim)) return 0;
        }
        upvals[u].slot = slot;
        upvals[u].name = ev->name;
        upvals[u].prim = uprim;
    }
    return 1;
}

static int vm_coro_pc_in_handler(const toad_vm_try_handler_t *h, uint16_t pc) {
    if (pc >= h->try_start && pc < h->try_end) return 1;
    if (h->catch_pc != UINT16_MAX && pc >= h->catch_pc && pc < h->catch_end) return 2;
    if (h->finally_pc != UINT16_MAX && pc >= h->finally_pc && pc < h->finally_end) return 3;
    return 0;
}

static uint16_t vm_coro_find_handler(const toad_bc_chunk_t *chunk, uint16_t pc) {
    for (int i = (int)chunk->num_try - 1; i >= 0; --i) {
        if (vm_coro_pc_in_handler(&chunk->try_handlers[i], pc) != 0)
            return (uint16_t)i;
    }
    return UINT16_MAX;
}

static int vm_coro_push_pending(toad_vm_coro_state_t *coro, toad_vm_pending_comp_t comp) {
    if (coro->pending_depth >= coro->pending_cap) {
        uint8_t new_cap = coro->pending_cap ? (uint8_t)(coro->pending_cap * 2u) : 4u;
        toad_vm_pending_comp_t *grown = (toad_vm_pending_comp_t *)realloc(
            coro->pending, (size_t)new_cap * sizeof(*grown));
        if (!grown) {
            toad_value_destroy(&comp.value);
            return 0;
        }
        coro->pending = grown;
        coro->pending_cap = new_cap;
    }
    coro->pending[coro->pending_depth++] = comp;
    return 1;
}

static void vm_coro_pop_override(toad_vm_coro_state_t *coro, uint16_t hidx) {
    if (coro->pending_depth > 0 &&
        coro->pending[coro->pending_depth - 1].handler_idx == hidx) {
        toad_value_destroy(&coro->pending[coro->pending_depth - 1].value);
        coro->pending_depth--;
    }
}

/* Returns: 1 = caught/finally entered (*out_pc set), 0 = uncaught (err_val still owned), -1 = OOM */
static int vm_coro_unwind_throw(toad_vm_coro_state_t *coro, uint16_t start_hidx,
                                uint16_t origin_pc, toad_value_t *err_val,
                                uint16_t *out_pc) {
    const toad_bc_chunk_t *chunk = coro->chunk;
    uint16_t hidx = start_hidx;
    while (hidx != UINT16_MAX) {
        const toad_vm_try_handler_t *h = &chunk->try_handlers[hidx];
        int region = vm_coro_pc_in_handler(h, origin_pc);
        if (region == 1) {
            if (h->catch_pc != UINT16_MAX) {
                toad_value_destroy(err_val);
                *out_pc = h->catch_pc;
                return 1;
            }
            if (h->finally_pc != UINT16_MAX) {
                toad_vm_pending_comp_t comp = {
                    .kind = VM_COMP_THROW,
                    .from_gen_return = 0,
                    .handler_idx = hidx,
                    .target_pc = 0,
                    .value = *err_val
                };
                *err_val = (toad_value_t){.type = TOAD_VAL_NULL};
                if (!vm_coro_push_pending(coro, comp)) return -1;
                *out_pc = h->finally_pc;
                return 1;
            }
        } else if (region == 2) {
            if (h->finally_pc != UINT16_MAX) {
                toad_vm_pending_comp_t comp = {
                    .kind = VM_COMP_THROW,
                    .from_gen_return = 0,
                    .handler_idx = hidx,
                    .target_pc = 0,
                    .value = *err_val
                };
                *err_val = (toad_value_t){.type = TOAD_VAL_NULL};
                if (!vm_coro_push_pending(coro, comp)) return -1;
                *out_pc = h->finally_pc;
                return 1;
            }
        } else if (region == 3) {
            vm_coro_pop_override(coro, hidx);
        }
        origin_pc = h->try_start;
        hidx = h->parent_idx;
    }
    return 0;
}

/* Returns: 1 = finally entered (*out_pc set), 0 = ready to finish (*val still owned), -1 = OOM */
static int vm_coro_unwind_return(toad_vm_coro_state_t *coro, uint16_t start_hidx,
                                 uint16_t origin_pc, toad_value_t *val,
                                 uint8_t from_gen_return, uint16_t *out_pc) {
    const toad_bc_chunk_t *chunk = coro->chunk;
    uint16_t hidx = start_hidx;
    while (hidx != UINT16_MAX) {
        const toad_vm_try_handler_t *h = &chunk->try_handlers[hidx];
        int region = vm_coro_pc_in_handler(h, origin_pc);
        if ((region == 1 || region == 2) && h->finally_pc != UINT16_MAX) {
            toad_vm_pending_comp_t comp = {
                .kind = VM_COMP_RETURN,
                .from_gen_return = from_gen_return,
                .handler_idx = hidx,
                .target_pc = 0,
                .value = *val
            };
            *val = (toad_value_t){.type = TOAD_VAL_NULL};
            if (!vm_coro_push_pending(coro, comp)) return -1;
            *out_pc = h->finally_pc;
            return 1;
        } else if (region == 3) {
            vm_coro_pop_override(coro, hidx);
        }
        origin_pc = h->try_start;
        hidx = h->parent_idx;
    }
    return 0;
}

/* Returns: 1 = finally entered (*out_pc set), 0 = jump to target_pc (*out_pc set), -1 = OOM */
static int vm_coro_unwind_jump(toad_vm_coro_state_t *coro, uint16_t start_hidx,
                               uint16_t origin_pc, uint16_t target_pc,
                               uint16_t *out_pc) {
    const toad_bc_chunk_t *chunk = coro->chunk;
    uint16_t hidx = start_hidx;
    while (hidx != UINT16_MAX) {
        const toad_vm_try_handler_t *h = &chunk->try_handlers[hidx];
        if (vm_coro_pc_in_handler(h, target_pc) != 0) break;
        int region = vm_coro_pc_in_handler(h, origin_pc);
        if ((region == 1 || region == 2) && h->finally_pc != UINT16_MAX) {
            toad_vm_pending_comp_t comp = {
                .kind = VM_COMP_JUMP,
                .from_gen_return = 0,
                .handler_idx = hidx,
                .target_pc = target_pc,
                .value = {.type = TOAD_VAL_NULL}
            };
            if (!vm_coro_push_pending(coro, comp)) return -1;
            *out_pc = h->finally_pc;
            return 1;
        } else if (region == 3) {
            vm_coro_pop_override(coro, hidx);
        }
        origin_pc = h->try_start;
        hidx = h->parent_idx;
    }
    *out_pc = target_pc;
    return 0;
}

static int vm_coro_check_return_value(const toad_bc_chunk_t *chunk,
                                      const toad_type_t *contract,
                                      toad_value_t *val, toad_env_t *caller) {
    if (chunk->ret_prim == VM_PRIM_VOID) {
        toad_value_destroy(val);
        *val = (toad_value_t){.type = TOAD_VAL_NULL};
        return 1;
    }
    if (chunk->ret_prim != VM_PRIM_ANY) {
        toad_reg_t rv;
        if (!vm_reg_from_value_ptr(val, &rv) || !vm_reg_matches_prim(chunk->ret_prim, rv)) {
            const toad_type_t *rt = chunk->is_async_fn
                                        ? contract
                                        : ((contract && contract->children) ? contract->children->next : NULL);
            const char *where = chunk->is_async_fn ? "Return value" : "Generator return value";
            if (rt) toad_check_value(rt, *val, caller, chunk->root_node, where);
            else throw_error(caller, chunk->root_node, "Type error for %s", where);
            return 0;
        }
    }
    return 1;
}

toad_vm_coro_state_t *toad_vm_coro_create(const toad_bc_chunk_t *chunk, toad_env_t *frame) {
#if !TOAD_VM_ENABLED
    (void)chunk; (void)frame;
    return NULL;
#else
    if (!g_toad_vm_enabled || !chunk || (!chunk->is_generator && !chunk->is_async_fn) ||
        !frame || frame->exec_script_body || chunk->num_regs == 0 ||
        chunk->num_ext > TOAD_VM_MAX_CORO_UPVALS || chunk->num_vecs > 0 ||
        chunk->num_objs > 0 || chunk->num_fields > 0 || chunk->num_calls > 0)
        return NULL;
    if (!vm_validate_math_mask(chunk->math_mask, frame)) return NULL;

    if (chunk->num_ext > 0) {
        vm_upval_binding_t probe[TOAD_VM_MAX_CORO_UPVALS];
        if (!vm_coro_bind_upvals(chunk, frame, probe, 1)) return NULL;
    }

    size_t sz = sizeof(toad_vm_coro_state_t) + (size_t)chunk->num_regs * sizeof(toad_reg_t);
    toad_vm_coro_state_t *coro = (toad_vm_coro_state_t *)calloc(1, sz);
    if (!coro) return NULL;
    coro->chunk = chunk;
    coro->frame = frame;
    coro->pc = 0;
    coro->resume_dst = 255u;
    coro->started = 0;
    coro->num_regs = chunk->num_regs;

    for (uint8_t i = 0; i < chunk->param_count; ++i) {
        toad_value_t v = toad_env_get(frame, chunk->param_names[i]);
        if (!vm_reg_from_value_ptr(&v, &coro->regs[i])) {
            free(coro);
            return NULL;
        }
    }
    return coro;
#endif
}

void toad_vm_coro_destroy(toad_vm_coro_state_t *coro) {
    if (!coro) return;
    for (uint8_t i = 0; i < coro->pending_depth; ++i)
        toad_value_destroy(&coro->pending[i].value);
    free(coro->pending);
    free(coro);
}

size_t toad_vm_coro_bytes(const toad_vm_coro_state_t *coro) {
    if (!coro) return 0;
    size_t total = sizeof(toad_vm_coro_state_t) + (size_t)coro->num_regs * sizeof(toad_reg_t);
    if (coro->pending_cap > 0) {
        size_t pbytes = (size_t)coro->pending_cap * sizeof(toad_vm_pending_comp_t);
        if (pbytes > SIZE_MAX - total) return SIZE_MAX;
        total += pbytes;
        for (uint8_t i = 0; i < coro->pending_depth; ++i) {
            size_t vb = toad_value_retained_bytes(&coro->pending[i].value);
            if (vb == SIZE_MAX || vb > SIZE_MAX - total) return SIZE_MAX;
            total += vb;
        }
    }
    return total;
}

/* Returns: 3 = AWAITING, 2 = YIELDED, 1 = DONE, -1 = ERROR */
static int vm_coro_step_core(toad_vm_coro_state_t *coro, toad_generator_action_t action,
                             toad_value_t input, const toad_type_t *contract,
                             toad_env_t *caller, toad_value_t *out,
                             toad_reg_t *out_reg, uint32_t *io_loops_rem,
                             uint32_t *io_nodes_rem) {
#if !TOAD_VM_ENABLED
    (void)coro; (void)action; (void)input; (void)contract; (void)caller; (void)out;
    (void)out_reg; (void)io_loops_rem; (void)io_nodes_rem;
    return -1;
#else
    if (!coro || !coro->chunk || !caller || (!out && !out_reg)) return -1;
    const toad_bc_chunk_t *const chunk = coro->chunk;
    toad_reg_t *const regs = coro->regs;
    const toad_reg_t *const consts = chunk->consts;
    const uint32_t *pc = chunk->code + coro->pc;
    uint32_t ins;
    int shared_budget = (io_loops_rem != NULL && io_nodes_rem != NULL);

    vm_upval_binding_t upvals[TOAD_VM_MAX_CORO_UPVALS];
    if (VM_UNLIKELY(chunk->num_ext > 0)) {
        if (!vm_coro_bind_upvals(chunk, coro->frame, upvals, 0)) {
            throw_error(caller, chunk->root_node, "Captured variable is no longer accessible");
            return -1;
        }
    }

    int has_safe_point = shared_budget ? 0 : (caller->safe_point != NULL);
    uint32_t loops_rem = 0;
    uint32_t nodes_rem = 0;

    if (!coro->started) {
        coro->started = 1;
        uint32_t init_cost = (uint32_t)chunk->entry_nodes;
        if (has_safe_point) {
            if (init_cost > 0 &&
                caller->safe_point(caller->safe_point_user_data,
                                   TOAD_SAFE_POINT_STEP, init_cost) != 0) {
                caller->aborted = 1;
                return -1;
            }
        } else {
            loops_rem = shared_budget ? *io_loops_rem
                      : (caller->curr_loop_iterations <= caller->max_loop_iterations
                             ? caller->max_loop_iterations - caller->curr_loop_iterations
                             : 0u);
            nodes_rem = shared_budget ? *io_nodes_rem
                      : (caller->curr_nodes <= caller->max_nodes
                             ? caller->max_nodes - caller->curr_nodes
                             : 0u);
            if (nodes_rem < init_cost) {
                if (shared_budget) { *io_loops_rem = loops_rem; *io_nodes_rem = 0u; }
                caller->curr_nodes = caller->max_nodes;
                caller->aborted = 1;
                snprintf(caller->error_msg, sizeof(caller->error_msg), "Node limit exceeded");
                return -1;
            }
            nodes_rem -= init_cost;
        }
    } else {
        if (!has_safe_point) {
            loops_rem = shared_budget ? *io_loops_rem
                      : (caller->curr_loop_iterations <= caller->max_loop_iterations
                             ? caller->max_loop_iterations - caller->curr_loop_iterations
                             : 0u);
            nodes_rem = shared_budget ? *io_nodes_rem
                      : (caller->curr_nodes <= caller->max_nodes
                             ? caller->max_nodes - caller->curr_nodes
                             : 0u);
        }
        if (action == TOAD_GEN_THROW) {
            coro->resume_dst = 255u;
            if (chunk->num_try > 0 && coro->pc > 0) {
                uint16_t suspend_pc = (uint16_t)(coro->pc - 1u);
                uint16_t hidx = vm_coro_find_handler(chunk, suspend_pc);
                if (hidx != UINT16_MAX) {
                    toad_value_t err_val = toad_value_clone_to_env(input, coro->frame);
                    if (coro->frame->aborted) {
                        toad_value_destroy(&err_val);
                        caller->aborted = 1;
                        memcpy(caller->error_msg, coro->frame->error_msg, sizeof(caller->error_msg));
                        return -1;
                    }
                    uint16_t next_pc = 0;
                    int urc = vm_coro_unwind_throw(coro, hidx, suspend_pc, &err_val, &next_pc);
                    if (urc < 0) {
                        caller->aborted = 1;
                        snprintf(caller->error_msg, sizeof(caller->error_msg), "Out of memory");
                        return -1;
                    }
                    if (urc == 1) {
                        pc = chunk->code + next_pc;
                        goto coro_dispatch_start;
                    }
                    toad_value_destroy(&err_val);
                }
            }
            caller->flow = toad_FLOW_THROW;
            caller->error_value = toad_value_clone_to_env(input, caller);
            return -1;
        }
        if (action == TOAD_GEN_RETURN) {
            coro->resume_dst = 255u;
            if (chunk->num_try > 0 && coro->pc > 0) {
                uint16_t suspend_pc = (uint16_t)(coro->pc - 1u);
                uint16_t hidx = vm_coro_find_handler(chunk, suspend_pc);
                if (hidx != UINT16_MAX) {
                    toad_value_t ret_val = toad_value_clone_to_env(input, coro->frame);
                    if (coro->frame->aborted) {
                        toad_value_destroy(&ret_val);
                        caller->aborted = 1;
                        memcpy(caller->error_msg, coro->frame->error_msg, sizeof(caller->error_msg));
                        return -1;
                    }
                    uint16_t next_pc = 0;
                    int urc = vm_coro_unwind_return(coro, hidx, suspend_pc, &ret_val, 1, &next_pc);
                    if (urc < 0) {
                        caller->aborted = 1;
                        snprintf(caller->error_msg, sizeof(caller->error_msg), "Out of memory");
                        return -1;
                    }
                    if (urc == 1) {
                        pc = chunk->code + next_pc;
                        goto coro_dispatch_start;
                    }
                    *out = toad_value_clone_to_env(ret_val, caller);
                    toad_value_destroy(&ret_val);
                    coro->pc = chunk->code_count;
                    return caller->aborted ? -1 : 1;
                }
            }
            *out = toad_value_clone_to_env(input, caller);
            coro->pc = chunk->code_count;
            return caller->aborted ? -1 : 1;
        }
        if (coro->resume_dst != 255u) {
            toad_reg_t in_r;
            if (!vm_reg_from_value_ptr(&input, &in_r)) {
                throw_error(caller, chunk->root_node,
                            chunk->is_async_fn ? "Awaited value type mismatch"
                                               : "Generator input type mismatch");
                return -1;
            }
            regs[coro->resume_dst] = in_r;
            coro->resume_dst = 255u;
        }
    }

coro_dispatch_start:;
    const char *err_msg = NULL;

#if VM_USE_COMPUTED_GOTO
    static const void *const cdispatch[VM_OP_COUNT] = {
        [VM_OP_LOADK]          = &&cop_LOADK,
        [VM_OP_LOADI]          = &&cop_LOADI,
        [VM_OP_LOADNULL]       = &&cop_LOADNULL,
        [VM_OP_LOADBOOL]       = &&cop_LOADBOOL,
        [VM_OP_MOVE]           = &&cop_MOVE,
        [VM_OP_ADD]            = &&cop_ADD,
        [VM_OP_SUB]            = &&cop_SUB,
        [VM_OP_MUL]            = &&cop_MUL,
        [VM_OP_DIV]            = &&cop_DIV,
        [VM_OP_MOD]            = &&cop_MOD,
        [VM_OP_POW]            = &&cop_POW,
        [VM_OP_ADDI]           = &&cop_ADDI,
        [VM_OP_MULI]           = &&cop_MULI,
        [VM_OP_ADDK]           = &&cop_ADDK,
        [VM_OP_SUBK]           = &&cop_SUBK,
        [VM_OP_MULK]           = &&cop_MULK,
        [VM_OP_DIVK]           = &&cop_DIVK,
        [VM_OP_MODK]           = &&cop_MODK,
        [VM_OP_NEG]            = &&cop_NEG,
        [VM_OP_POS]            = &&cop_POS,
        [VM_OP_NOT]            = &&cop_NOT,
        [VM_OP_TOBOOL]         = &&cop_TOBOOL,
        [VM_OP_LT]             = &&cop_LT,
        [VM_OP_LE]             = &&cop_LE,
        [VM_OP_EQ]             = &&cop_EQ,
        [VM_OP_NE]             = &&cop_NE,
        [VM_OP_STRICT_EQ]      = &&cop_STRICT_EQ,
        [VM_OP_STRICT_NE]      = &&cop_STRICT_NE,
        [VM_OP_JMP]            = &&cop_JMP,
        [VM_OP_JUMPIF]         = &&cop_JUMPIF,
        [VM_OP_JUMPIFNOT]      = &&cop_JUMPIFNOT,
        [VM_OP_JMPNOTNULL]     = &&cop_JMPNOTNULL,
        [VM_OP_JGE_S]          = &&cop_JGE_S,
        [VM_OP_JGT_S]          = &&cop_JGT_S,
        [VM_OP_JNE_S]          = &&cop_JNE_S,
        [VM_OP_JEQ_S]          = &&cop_JEQ_S,
        [VM_OP_JGE_K]          = &&cop_JGE_K,
        [VM_OP_JGT_K]          = &&cop_JGT_K,
        [VM_OP_JLE_K]          = &&cop_JLE_K,
        [VM_OP_JLT_K]          = &&cop_JLT_K,
        [VM_OP_MODK_JNZ]       = &&cop_MODK_JNZ,
        [VM_OP_MODK_JZ]        = &&cop_MODK_JZ,
        [VM_OP_JNZ_S]          = &&cop_JNZ_S,
        [VM_OP_JZ_S]           = &&cop_JZ_S,
        [VM_OP_LOOP_TICK]      = &&cop_LOOP_TICK,
        [VM_OP_LOOP_JMP]       = &&cop_LOOP_JMP,
        [VM_OP_FORPREP_I]      = &&cop_FORPREP_I,
        [VM_OP_FORLOOP_I]      = &&cop_FORLOOP_I,
        [VM_OP_FOR_OF_NEXT]    = &&cop_UNSUPPORTED,
        [VM_OP_VEC_GET_F]      = &&cop_UNSUPPORTED,
        [VM_OP_VEC_SET_F]      = &&cop_UNSUPPORTED,
        [VM_OP_VEC_ADD_F]      = &&cop_UNSUPPORTED,
        [VM_OP_MATH1]          = &&cop_MATH1,
        [VM_OP_MATH_MIN]       = &&cop_MATH_MIN,
        [VM_OP_MATH_MAX]       = &&cop_MATH_MAX,
        [VM_OP_GETFIELD_IC]    = &&cop_UNSUPPORTED,
        [VM_OP_SETFIELD_IC]    = &&cop_UNSUPPORTED,
        [VM_OP_GETUPVAL]       = &&cop_GETUPVAL,
        [VM_OP_SETUPVAL]       = &&cop_SETUPVAL,
        [VM_OP_CALL_VM]        = &&cop_UNSUPPORTED,
        [VM_OP_MAP_GET_K]      = &&cop_UNSUPPORTED,
        [VM_OP_MAP_INDEX]      = &&cop_UNSUPPORTED,
        [VM_OP_CHECK_NUM]      = &&cop_CHECK_NUM,
        [VM_OP_CHECK_EXT_TYPE] = &&cop_UNSUPPORTED,
        [VM_OP_CHECK_PRIM]     = &&cop_CHECK_PRIM,
        [VM_OP_YIELD]          = &&cop_YIELD,
        [VM_OP_AWAIT_CALL]     = &&cop_AWAIT_CALL,
        [VM_OP_THROW]          = &&cop_THROW,
        [VM_OP_UNWIND_JMP]     = &&cop_UNWIND_JMP,
        [VM_OP_END_FINALLY]    = &&cop_END_FINALLY,
        [VM_OP_RETURN]         = &&cop_RETURN,
        [VM_OP_HALT]           = &&cop_RETURN
    };
#define CVM_NEXT() do { ins = *pc++; goto *cdispatch[VM_OP(ins)]; } while (0)
#define CVM_CASE(name) cop_##name:
#define CVM_BEGIN() CVM_NEXT();
#define CVM_END()
#else
#define CVM_NEXT() break
#define CVM_CASE(name) case VM_OP_##name:
#define CVM_BEGIN() for (;;) { ins = *pc++; switch (VM_OP(ins)) {
#define CVM_END() default: goto cfail_aborted; } }
#endif

    CVM_BEGIN()

    CVM_CASE(LOADK) { regs[VM_A(ins)] = consts[VM_BX(ins)]; CVM_NEXT(); }
    CVM_CASE(LOADI) { regs[VM_A(ins)] = vm_reg_int((int64_t)VM_SBX(ins)); CVM_NEXT(); }
    CVM_CASE(LOADNULL) { regs[VM_A(ins)] = vm_reg_null(); CVM_NEXT(); }
    CVM_CASE(LOADBOOL) { regs[VM_A(ins)] = vm_reg_bool(VM_B(ins) != 0); CVM_NEXT(); }
    CVM_CASE(MOVE) { regs[VM_A(ins)] = regs[VM_B(ins)]; CVM_NEXT(); }

    CVM_CASE(ADD) {
        const toad_reg_t *lp = &regs[VM_B(ins)], *rp = &regs[VM_C(ins)];
        if (VM_LIKELY(lp->tag == TOAD_REG_INT && rp->tag == TOAD_REG_INT)) {
            int64_t res;
            if (VM_UNLIKELY(!vm_i64_add(lp->u.i, rp->u.i, &res))) { err_msg = "int64 addition overflow"; goto cfail_error; }
            regs[VM_A(ins)] = vm_reg_int(res);
        } else if (VM_LIKELY(lp->tag == TOAD_REG_NUM && rp->tag == TOAD_REG_NUM)) {
            regs[VM_A(ins)] = vm_reg_num(lp->u.n + rp->u.n);
        } else {
            regs[VM_A(ins)] = vm_reg_num(vm_reg_to_double(lp) + vm_reg_to_double(rp));
        }
        CVM_NEXT();
    }
    CVM_CASE(SUB) {
        const toad_reg_t *lp = &regs[VM_B(ins)], *rp = &regs[VM_C(ins)];
        if (VM_LIKELY(lp->tag == TOAD_REG_INT && rp->tag == TOAD_REG_INT)) {
            int64_t res;
            if (VM_UNLIKELY(!vm_i64_sub(lp->u.i, rp->u.i, &res))) { err_msg = "int64 subtraction overflow"; goto cfail_error; }
            regs[VM_A(ins)] = vm_reg_int(res);
        } else if (VM_LIKELY(lp->tag == TOAD_REG_NUM && rp->tag == TOAD_REG_NUM)) {
            regs[VM_A(ins)] = vm_reg_num(lp->u.n - rp->u.n);
        } else {
            regs[VM_A(ins)] = vm_reg_num(vm_reg_to_double(lp) - vm_reg_to_double(rp));
        }
        CVM_NEXT();
    }
    CVM_CASE(MUL) {
        const toad_reg_t *lp = &regs[VM_B(ins)], *rp = &regs[VM_C(ins)];
        if (VM_LIKELY(lp->tag == TOAD_REG_INT && rp->tag == TOAD_REG_INT)) {
            int64_t res;
            if (VM_UNLIKELY(!vm_i64_mul(lp->u.i, rp->u.i, &res))) { err_msg = "int64 multiplication overflow"; goto cfail_error; }
            regs[VM_A(ins)] = vm_reg_int(res);
        } else if (VM_LIKELY(lp->tag == TOAD_REG_NUM && rp->tag == TOAD_REG_NUM)) {
            regs[VM_A(ins)] = vm_reg_num(lp->u.n * rp->u.n);
        } else {
            regs[VM_A(ins)] = vm_reg_num(vm_reg_to_double(lp) * vm_reg_to_double(rp));
        }
        CVM_NEXT();
    }
    CVM_CASE(DIV) {
        const toad_reg_t *lp = &regs[VM_B(ins)], *rp = &regs[VM_C(ins)];
        if (VM_LIKELY(lp->tag == TOAD_REG_INT && rp->tag == TOAD_REG_INT)) {
            if (VM_UNLIKELY(rp->u.i == 0)) { err_msg = "Division by zero"; goto cfail_error; }
            vm_fast_i64_div(lp->u.i, rp->u.i, &regs[VM_A(ins)]);
        } else {
            double dr = vm_reg_to_double(rp);
            if (VM_UNLIKELY(fabs(dr) < 1e-15)) { err_msg = "Division by zero"; goto cfail_error; }
            regs[VM_A(ins)] = vm_reg_num(vm_reg_to_double(lp) / dr);
        }
        CVM_NEXT();
    }
    CVM_CASE(MOD) {
        const toad_reg_t *lp = &regs[VM_B(ins)], *rp = &regs[VM_C(ins)];
        if (VM_LIKELY(lp->tag == TOAD_REG_INT && rp->tag == TOAD_REG_INT)) {
            if (VM_UNLIKELY(rp->u.i == 0)) { err_msg = "Modulo by zero"; goto cfail_error; }
            regs[VM_A(ins)] = vm_reg_int(vm_fast_i64_mod(lp->u.i, rp->u.i));
        } else {
            double dr = vm_reg_to_double(rp);
            if (VM_UNLIKELY(fabs(dr) < 1e-15)) { err_msg = "Modulo by zero"; goto cfail_error; }
            regs[VM_A(ins)] = vm_reg_num(fmod(vm_reg_to_double(lp), dr));
        }
        CVM_NEXT();
    }
    CVM_CASE(POW) {
        regs[VM_A(ins)] = vm_reg_num(pow(vm_reg_to_double(&regs[VM_B(ins)]), vm_reg_to_double(&regs[VM_C(ins)])));
        CVM_NEXT();
    }
    CVM_CASE(ADDI) {
        const toad_reg_t *lp = &regs[VM_B(ins)];
        int64_t imm = (int64_t)VM_C_S8(ins);
        if (VM_LIKELY(lp->tag == TOAD_REG_INT)) {
            int64_t res;
            if (VM_UNLIKELY(!vm_i64_add(lp->u.i, imm, &res))) { err_msg = "int64 addition overflow"; goto cfail_error; }
            regs[VM_A(ins)] = vm_reg_int(res);
        } else {
            regs[VM_A(ins)] = vm_reg_num(vm_reg_to_double(lp) + (double)imm);
        }
        CVM_NEXT();
    }
    CVM_CASE(MULI) {
        const toad_reg_t *lp = &regs[VM_B(ins)];
        int64_t imm = (int64_t)VM_C_S8(ins);
        if (VM_LIKELY(lp->tag == TOAD_REG_INT)) {
            int64_t res;
            if (VM_UNLIKELY(!vm_i64_mul(lp->u.i, imm, &res))) { err_msg = "int64 multiplication overflow"; goto cfail_error; }
            regs[VM_A(ins)] = vm_reg_int(res);
        } else {
            regs[VM_A(ins)] = vm_reg_num(vm_reg_to_double(lp) * (double)imm);
        }
        CVM_NEXT();
    }
    CVM_CASE(ADDK) {
        const toad_reg_t *lp = &regs[VM_B(ins)], *rp = &consts[VM_C(ins)];
        if (VM_LIKELY(lp->tag == TOAD_REG_INT && rp->tag == TOAD_REG_INT)) {
            int64_t res;
            if (VM_UNLIKELY(!vm_i64_add(lp->u.i, rp->u.i, &res))) { err_msg = "int64 addition overflow"; goto cfail_error; }
            regs[VM_A(ins)] = vm_reg_int(res);
        } else {
            regs[VM_A(ins)] = vm_reg_num(vm_reg_to_double(lp) + vm_reg_to_double(rp));
        }
        CVM_NEXT();
    }
    CVM_CASE(SUBK) {
        const toad_reg_t *lp = &regs[VM_B(ins)], *rp = &consts[VM_C(ins)];
        if (VM_LIKELY(lp->tag == TOAD_REG_INT && rp->tag == TOAD_REG_INT)) {
            int64_t res;
            if (VM_UNLIKELY(!vm_i64_sub(lp->u.i, rp->u.i, &res))) { err_msg = "int64 subtraction overflow"; goto cfail_error; }
            regs[VM_A(ins)] = vm_reg_int(res);
        } else {
            regs[VM_A(ins)] = vm_reg_num(vm_reg_to_double(lp) - vm_reg_to_double(rp));
        }
        CVM_NEXT();
    }
    CVM_CASE(MULK) {
        const toad_reg_t *lp = &regs[VM_B(ins)], *rp = &consts[VM_C(ins)];
        if (VM_LIKELY(lp->tag == TOAD_REG_INT && rp->tag == TOAD_REG_INT)) {
            int64_t res;
            if (VM_UNLIKELY(!vm_i64_mul(lp->u.i, rp->u.i, &res))) { err_msg = "int64 multiplication overflow"; goto cfail_error; }
            regs[VM_A(ins)] = vm_reg_int(res);
        } else {
            regs[VM_A(ins)] = vm_reg_num(vm_reg_to_double(lp) * vm_reg_to_double(rp));
        }
        CVM_NEXT();
    }
    CVM_CASE(DIVK) {
        const toad_reg_t *lp = &regs[VM_B(ins)], *rp = &consts[VM_C(ins)];
        if (VM_LIKELY(lp->tag == TOAD_REG_INT && rp->tag == TOAD_REG_INT)) {
            if (VM_UNLIKELY(rp->u.i == 0)) { err_msg = "Division by zero"; goto cfail_error; }
            vm_fast_i64_div(lp->u.i, rp->u.i, &regs[VM_A(ins)]);
        } else {
            double dr = vm_reg_to_double(rp);
            if (VM_UNLIKELY(fabs(dr) < 1e-15)) { err_msg = "Division by zero"; goto cfail_error; }
            regs[VM_A(ins)] = vm_reg_num(vm_reg_to_double(lp) / dr);
        }
        CVM_NEXT();
    }
    CVM_CASE(MODK) {
        const toad_reg_t *lp = &regs[VM_B(ins)], *rp = &consts[VM_C(ins)];
        if (VM_LIKELY(lp->tag == TOAD_REG_INT && rp->tag == TOAD_REG_INT)) {
            if (VM_UNLIKELY(rp->u.i == 0)) { err_msg = "Modulo by zero"; goto cfail_error; }
            regs[VM_A(ins)] = vm_reg_int(vm_fast_i64_mod(lp->u.i, rp->u.i));
        } else {
            double dr = vm_reg_to_double(rp);
            if (VM_UNLIKELY(fabs(dr) < 1e-15)) { err_msg = "Modulo by zero"; goto cfail_error; }
            regs[VM_A(ins)] = vm_reg_num(fmod(vm_reg_to_double(lp), dr));
        }
        CVM_NEXT();
    }
    CVM_CASE(NEG) {
        const toad_reg_t *sp = &regs[VM_B(ins)];
        if (sp->tag == TOAD_REG_INT) {
            if (VM_UNLIKELY(sp->u.i == INT64_MIN)) { err_msg = "int64 negation overflow"; goto cfail_error; }
            regs[VM_A(ins)] = vm_reg_int(-sp->u.i);
        } else {
            regs[VM_A(ins)] = vm_reg_num(-vm_reg_to_double(sp));
        }
        CVM_NEXT();
    }
    CVM_CASE(POS) {
        const toad_reg_t *sp = &regs[VM_B(ins)];
        regs[VM_A(ins)] = (sp->tag == TOAD_REG_INT) ? *sp : vm_reg_num(vm_reg_to_double(sp));
        CVM_NEXT();
    }
    CVM_CASE(NOT) { regs[VM_A(ins)] = vm_reg_bool(!vm_reg_truthy(&regs[VM_B(ins)])); CVM_NEXT(); }
    CVM_CASE(TOBOOL) { regs[VM_A(ins)] = vm_reg_bool(vm_reg_truthy(&regs[VM_B(ins)])); CVM_NEXT(); }
    CVM_CASE(LT) { regs[VM_A(ins)] = vm_reg_bool(vm_reg_lt(&regs[VM_B(ins)], &regs[VM_C(ins)])); CVM_NEXT(); }
    CVM_CASE(LE) { regs[VM_A(ins)] = vm_reg_bool(vm_reg_le(&regs[VM_B(ins)], &regs[VM_C(ins)])); CVM_NEXT(); }
    CVM_CASE(EQ) { regs[VM_A(ins)] = vm_reg_bool(vm_reg_eq(&regs[VM_B(ins)], &regs[VM_C(ins)])); CVM_NEXT(); }
    CVM_CASE(NE) { regs[VM_A(ins)] = vm_reg_bool(!vm_reg_eq(&regs[VM_B(ins)], &regs[VM_C(ins)])); CVM_NEXT(); }
    CVM_CASE(STRICT_EQ) { regs[VM_A(ins)] = vm_reg_bool(vm_reg_strict_eq(&regs[VM_B(ins)], &regs[VM_C(ins)])); CVM_NEXT(); }
    CVM_CASE(STRICT_NE) { regs[VM_A(ins)] = vm_reg_bool(!vm_reg_strict_eq(&regs[VM_B(ins)], &regs[VM_C(ins)])); CVM_NEXT(); }

    CVM_CASE(JMP) { pc += VM_SBX(ins); CVM_NEXT(); }
    CVM_CASE(JUMPIF) { if (vm_reg_truthy(&regs[VM_A(ins)])) pc += VM_SBX(ins); CVM_NEXT(); }
    CVM_CASE(JUMPIFNOT) { if (!vm_reg_truthy(&regs[VM_A(ins)])) pc += VM_SBX(ins); CVM_NEXT(); }
    CVM_CASE(JMPNOTNULL) { if (regs[VM_A(ins)].tag != TOAD_REG_NULL) pc += VM_SBX(ins); CVM_NEXT(); }
    CVM_CASE(JGE_S) { if (!vm_reg_lt(&regs[VM_A(ins)], &regs[VM_B(ins)])) pc += VM_C_S8(ins); CVM_NEXT(); }
    CVM_CASE(JGT_S) { if (!vm_reg_le(&regs[VM_A(ins)], &regs[VM_B(ins)])) pc += VM_C_S8(ins); CVM_NEXT(); }
    CVM_CASE(JNE_S) { if (!vm_reg_eq(&regs[VM_A(ins)], &regs[VM_B(ins)])) pc += VM_C_S8(ins); CVM_NEXT(); }
    CVM_CASE(JEQ_S) { if (vm_reg_eq(&regs[VM_A(ins)], &regs[VM_B(ins)])) pc += VM_C_S8(ins); CVM_NEXT(); }
    CVM_CASE(JGE_K) { if (!vm_reg_lt(&regs[VM_A(ins)], &consts[VM_B(ins)])) pc += VM_C_S8(ins); CVM_NEXT(); }
    CVM_CASE(JGT_K) { if (!vm_reg_le(&regs[VM_A(ins)], &consts[VM_B(ins)])) pc += VM_C_S8(ins); CVM_NEXT(); }
    CVM_CASE(JLE_K) { if (!vm_reg_lt(&consts[VM_B(ins)], &regs[VM_A(ins)])) pc += VM_C_S8(ins); CVM_NEXT(); }
    CVM_CASE(JLT_K) { if (!vm_reg_le(&consts[VM_B(ins)], &regs[VM_A(ins)])) pc += VM_C_S8(ins); CVM_NEXT(); }
    CVM_CASE(MODK_JNZ) {
        const toad_reg_t *lp = &regs[VM_A(ins)], *rp = &consts[VM_B(ins)];
        if (VM_LIKELY(lp->tag == TOAD_REG_INT && rp->tag == TOAD_REG_INT)) {
            if (VM_UNLIKELY(rp->u.i == 0)) { err_msg = "Modulo by zero"; goto cfail_error; }
            if (vm_fast_i64_mod(lp->u.i, rp->u.i) != 0) pc += VM_C_S8(ins);
        } else {
            double dr = vm_reg_to_double(rp);
            if (VM_UNLIKELY(fabs(dr) < 1e-15)) { err_msg = "Modulo by zero"; goto cfail_error; }
            if (fabs(fmod(vm_reg_to_double(lp), dr)) >= 1e-9) pc += VM_C_S8(ins);
        }
        CVM_NEXT();
    }
    CVM_CASE(MODK_JZ) {
        const toad_reg_t *lp = &regs[VM_A(ins)], *rp = &consts[VM_B(ins)];
        if (VM_LIKELY(lp->tag == TOAD_REG_INT && rp->tag == TOAD_REG_INT)) {
            if (VM_UNLIKELY(rp->u.i == 0)) { err_msg = "Modulo by zero"; goto cfail_error; }
            if (vm_fast_i64_mod(lp->u.i, rp->u.i) == 0) pc += VM_C_S8(ins);
        } else {
            double dr = vm_reg_to_double(rp);
            if (VM_UNLIKELY(fabs(dr) < 1e-15)) { err_msg = "Modulo by zero"; goto cfail_error; }
            if (fabs(fmod(vm_reg_to_double(lp), dr)) < 1e-9) pc += VM_C_S8(ins);
        }
        CVM_NEXT();
    }
    CVM_CASE(JNZ_S) {
        toad_reg_t l = regs[VM_A(ins)];
        if (l.tag == TOAD_REG_INT) { if (l.u.i != 0) pc += VM_SBX(ins); }
        else if (l.tag == TOAD_REG_NUM) { if (fabs(l.u.n) >= 1e-9) pc += VM_SBX(ins); }
        else if (l.tag == TOAD_REG_BOOL) { if (l.u.b != 0) pc += VM_SBX(ins); }
        else if (l.tag == TOAD_REG_NULL) { pc += VM_SBX(ins); }
        CVM_NEXT();
    }
    CVM_CASE(JZ_S) {
        toad_reg_t l = regs[VM_A(ins)];
        if (l.tag == TOAD_REG_INT) { if (l.u.i == 0) pc += VM_SBX(ins); }
        else if (l.tag == TOAD_REG_NUM) { if (fabs(l.u.n) < 1e-9) pc += VM_SBX(ins); }
        else if (l.tag == TOAD_REG_BOOL) { if (l.u.b == 0) pc += VM_SBX(ins); }
        CVM_NEXT();
    }
    CVM_CASE(LOOP_TICK) {
        uint32_t cost = VM_BX(ins);
        if (VM_UNLIKELY(loops_rem == 0)) {
            if (!vm_slow_loop_tick(caller, cost)) goto cfail_aborted;
        } else {
            --loops_rem;
            if (VM_UNLIKELY(nodes_rem < cost)) goto cfail_node_limit;
            nodes_rem -= cost;
        }
        CVM_NEXT();
    }
    CVM_CASE(LOOP_JMP) {
        uint32_t cost = VM_A(ins);
        if (VM_UNLIKELY(loops_rem == 0)) {
            if (!vm_slow_loop_tick(caller, cost)) goto cfail_aborted;
        } else {
            --loops_rem;
            if (VM_UNLIKELY(nodes_rem < cost)) goto cfail_node_limit;
            nodes_rem -= cost;
        }
        pc += VM_SBX(ins);
        CVM_NEXT();
    }
    CVM_CASE(FORPREP_I) {
        const toad_vm_for_meta_t *m = &chunk->for_meta[VM_A(ins)];
        int64_t idx = regs[m->var_reg].u.i;
        int64_t lim = regs[m->limit_reg].u.i;
        int cont = (m->op == 0) ? (idx < lim) : (m->op == 1) ? (idx <= lim)
                 : (m->op == 2) ? (idx > lim) : (idx >= lim);
        if (!cont) {
            pc += VM_SBX(ins);
        } else if (VM_UNLIKELY(loops_rem == 0)) {
            if (!vm_slow_loop_tick(caller, m->tick_nodes)) goto cfail_aborted;
        } else {
            --loops_rem;
            if (VM_UNLIKELY(nodes_rem < m->tick_nodes)) goto cfail_node_limit;
            nodes_rem -= m->tick_nodes;
        }
        CVM_NEXT();
    }
    CVM_CASE(FORLOOP_I) {
        const toad_vm_for_meta_t *m = &chunk->for_meta[VM_A(ins)];
        int64_t cur = regs[m->var_reg].u.i;
        int64_t lim = regs[m->limit_reg].u.i;
        int64_t next;
        if (VM_LIKELY(m->step == 1 && m->op == 0)) {
            next = cur + 1;
            regs[m->var_reg].u.i = next;
            if (VM_LIKELY(next < lim)) {
                if (VM_UNLIKELY(loops_rem == 0)) {
                    if (!vm_slow_loop_tick(caller, m->tick_nodes)) goto cfail_aborted;
                } else {
                    --loops_rem;
                    if (VM_UNLIKELY(nodes_rem < m->tick_nodes)) goto cfail_node_limit;
                    nodes_rem -= m->tick_nodes;
                }
                pc += VM_SBX(ins);
            }
            CVM_NEXT();
        }
        if (VM_UNLIKELY(!vm_i64_add(cur, (int64_t)m->step, &next))) {
            err_msg = m->step > 0 ? "int64 addition overflow" : "int64 subtraction overflow";
            goto cfail_error;
        }
        regs[m->var_reg].u.i = next;
        int cont = (m->op == 0) ? (next < lim) : (m->op == 1) ? (next <= lim)
                 : (m->op == 2) ? (next > lim) : (next >= lim);
        if (VM_LIKELY(cont)) {
            if (VM_UNLIKELY(loops_rem == 0)) {
                if (!vm_slow_loop_tick(caller, m->tick_nodes)) goto cfail_aborted;
            } else {
                --loops_rem;
                if (VM_UNLIKELY(nodes_rem < m->tick_nodes)) goto cfail_node_limit;
                nodes_rem -= m->tick_nodes;
            }
            pc += VM_SBX(ins);
        }
        CVM_NEXT();
    }
    CVM_CASE(MATH1) {
        double v = vm_reg_to_double(&regs[VM_B(ins)]);
        double r = 0.0;
        switch ((toad_fast_math_id_t)VM_C(ins)) {
            case TOAD_FAST_MATH_SIN:   r = sin(v); break;
            case TOAD_FAST_MATH_COS:   r = cos(v); break;
            case TOAD_FAST_MATH_TAN:   r = tan(v); break;
            case TOAD_FAST_MATH_SQRT:  r = sqrt(v); break;
            case TOAD_FAST_MATH_ABS:   r = fabs(v); break;
            case TOAD_FAST_MATH_EXP:   r = exp(v); break;
            case TOAD_FAST_MATH_LOG:   r = log(v); break;
            case TOAD_FAST_MATH_CEIL:  r = ceil(v); break;
            case TOAD_FAST_MATH_FLOOR: r = floor(v); break;
            case TOAD_FAST_MATH_ROUND: r = round(v); break;
            default: break;
        }
        regs[VM_A(ins)] = vm_reg_num(r);
        CVM_NEXT();
    }
    CVM_CASE(MATH_MIN) {
        double a = vm_reg_to_double(&regs[VM_B(ins)]), b = vm_reg_to_double(&regs[VM_C(ins)]);
        regs[VM_A(ins)] = vm_reg_num(a < b ? a : b);
        CVM_NEXT();
    }
    CVM_CASE(MATH_MAX) {
        double a = vm_reg_to_double(&regs[VM_B(ins)]), b = vm_reg_to_double(&regs[VM_C(ins)]);
        regs[VM_A(ins)] = vm_reg_num(a > b ? a : b);
        CVM_NEXT();
    }
    CVM_CASE(GETUPVAL) {
        const vm_upval_binding_t *uv = &upvals[VM_B(ins)];
        if (VM_UNLIKELY(!vm_reg_from_value_ptr(&uv->slot->value, &regs[VM_A(ins)]))) {
            err_msg = "Unexpected non-scalar captured value";
            goto cfail_error;
        }
        CVM_NEXT();
    }
    CVM_CASE(SETUPVAL) {
        const vm_upval_binding_t *uv = &upvals[VM_A(ins)];
        const toad_reg_t *vp = &regs[VM_B(ins)];
        if (VM_UNLIKELY(!vm_reg_tag_matches_prim(uv->prim, vp->tag))) {
            err_msg = "Type error: value does not match binding type";
            goto cfail_error;
        }
        if (VM_UNLIKELY(!vm_coro_is_scalar_type(uv->slot->value.type)))
            toad_value_destroy(&uv->slot->value);
        vm_write_scalar_value(&uv->slot->value, vp);
        if (uv->slot->revision != UINT64_MAX) ++uv->slot->revision;
        CVM_NEXT();
    }
    CVM_CASE(CHECK_NUM) {
        toad_reg_t r = regs[VM_A(ins)];
        if (VM_UNLIKELY(r.tag != TOAD_REG_INT && r.tag != TOAD_REG_NUM)) {
            err_msg = "Update requires a numeric binding";
            goto cfail_error;
        }
        CVM_NEXT();
    }
    CVM_CASE(CHECK_PRIM) {
        toad_reg_t r = regs[VM_A(ins)];
        if (VM_UNLIKELY(!vm_reg_matches_prim(VM_B(ins), r))) {
            err_msg = "Type error: value does not match binding type";
            goto cfail_error;
        }
        CVM_NEXT();
    }
    CVM_CASE(YIELD) {
        toad_reg_t yv = regs[VM_B(ins)];
        if (VM_UNLIKELY(chunk->yield_prim != VM_PRIM_ANY &&
                        !vm_reg_matches_prim(chunk->yield_prim, yv))) {
            if (shared_budget) { *io_loops_rem = loops_rem; *io_nodes_rem = nodes_rem; }
            vm_sync_budgets(caller, has_safe_point, loops_rem, nodes_rem);
            const toad_type_t *yt = contract ? contract->children : NULL;
            uint32_t err_pc = (uint32_t)(pc - chunk->code - 1);
            const toad_node_t *site = vm_find_site(chunk, err_pc);
            if (yt) toad_check_value(yt, vm_reg_to_value(yv), caller, site, "Yielded value");
            else throw_error(caller, site, "Type error for yielded value");
            return -1;
        }
        coro->pc = (uint32_t)(pc - chunk->code);
        coro->resume_dst = VM_A(ins);
        if (out_reg) {
            if (shared_budget) { *io_loops_rem = loops_rem; *io_nodes_rem = nodes_rem; }
            *out_reg = yv;
            return 2;
        }
        vm_sync_budgets(caller, has_safe_point, loops_rem, nodes_rem);
        *out = vm_reg_to_value(yv);
        return 2;
    }
    CVM_CASE(AWAIT_CALL) {
        uint8_t dst = VM_A(ins);
        const toad_vm_await_site_t *as = &chunk->await_sites[VM_B(ins)];
        uint8_t arg_base = VM_C(ins);
        uint16_t cur_pc = (uint16_t)(pc - chunk->code - 1);

        toad_value_t args[TOAD_VM_MAX_PARAMS];
        for (uint8_t i = 0; i < as->argc; ++i)
            args[i] = vm_reg_to_value(regs[arg_base + i]);

        vm_sync_budgets(caller, has_safe_point, loops_rem, nodes_rem);
        toad_env_t *fenv = coro->frame;
        fenv->max_recursion = caller->max_recursion;
        fenv->curr_recursion = caller->curr_recursion + 1u;
        fenv->max_loop_iterations = caller->max_loop_iterations;
        fenv->curr_loop_iterations = caller->curr_loop_iterations;
        fenv->max_nodes = caller->max_nodes;
        fenv->curr_nodes = caller->curr_nodes;
        fenv->max_external_value_bytes = caller->max_external_value_bytes;
        fenv->safe_point = caller->safe_point;
        fenv->safe_point_user_data = caller->safe_point_user_data;

        toad_value_t val = eval_vm_await_target(as->expr, as->argc, args, fenv);

        caller->curr_loop_iterations = fenv->curr_loop_iterations;
        caller->curr_nodes = fenv->curr_nodes;
        if (!has_safe_point) {
            loops_rem = caller->curr_loop_iterations <= caller->max_loop_iterations
                            ? caller->max_loop_iterations - caller->curr_loop_iterations
                            : 0u;
            nodes_rem = caller->curr_nodes <= caller->max_nodes
                            ? caller->max_nodes - caller->curr_nodes
                            : 0u;
        }

        if (VM_UNLIKELY(fenv->aborted)) {
            toad_value_destroy(&val);
            caller->aborted = 1;
            caller->error_line = fenv->error_line;
            caller->error_column = fenv->error_column;
            memcpy(caller->error_msg, fenv->error_msg, sizeof(caller->error_msg));
            return -1;
        }
        if (VM_UNLIKELY(fenv->flow == toad_FLOW_THROW)) {
            toad_value_destroy(&val);
            toad_value_t err_val = fenv->error_value;
            fenv->error_value = (toad_value_t){.type = TOAD_VAL_NULL};
            fenv->flow = toad_FLOW_NORMAL;
            if (chunk->num_try > 0) {
                uint16_t hidx = vm_coro_find_handler(chunk, cur_pc);
                if (hidx != UINT16_MAX) {
                    uint16_t next_pc = 0;
                    int urc = vm_coro_unwind_throw(coro, hidx, cur_pc, &err_val, &next_pc);
                    if (urc < 0) {
                        caller->aborted = 1;
                        snprintf(caller->error_msg, sizeof(caller->error_msg), "Out of memory");
                        return -1;
                    }
                    if (urc == 1) {
                        if (VM_UNLIKELY(chunk->num_ext > 0) &&
                            !vm_coro_bind_upvals(chunk, fenv, upvals, 0)) {
                            err_msg = "Captured variable is no longer accessible";
                            goto cfail_aborted;
                        }
                        pc = chunk->code + next_pc;
                        CVM_NEXT();
                    }
                }
            }
            caller->flow = toad_FLOW_THROW;
            caller->error_line = fenv->error_line;
            caller->error_column = fenv->error_column;
            memcpy(caller->error_msg, fenv->error_msg, sizeof(caller->error_msg));
            caller->error_value = toad_value_clone_to_env(err_val, caller);
            toad_value_destroy(&err_val);
            return -1;
        }

        if (vm_coro_is_awaitable(val)) {
            coro->pc = (uint32_t)(pc - chunk->code);
            coro->resume_dst = dst;
            *out = toad_value_clone_to_env(val, caller);
            toad_value_destroy(&val);
            return caller->aborted ? -1 : 3;
        }

        /* Non-awaitable value resolves immediately without suspending. */
        if (dst != 255u) {
            toad_reg_t rv;
            if (VM_UNLIKELY(!vm_reg_from_value_ptr(&val, &rv))) {
                toad_value_destroy(&val);
                err_msg = "Awaited value type mismatch";
                goto cfail_error;
            }
            regs[dst] = rv;
        }
        toad_value_destroy(&val);
        if (VM_UNLIKELY(chunk->num_ext > 0) &&
            !vm_coro_bind_upvals(chunk, fenv, upvals, 0)) {
            throw_error(caller, as->site, "Captured variable is no longer accessible");
            return -1;
        }
        CVM_NEXT();
    }
    CVM_CASE(THROW) {
        uint16_t cur_pc = (uint16_t)(pc - chunk->code - 1);
        toad_value_t err_val = {.type = TOAD_VAL_NULL};
        if (VM_B(ins) == 1) {
            const toad_node_t *site = vm_find_site(chunk, cur_pc);
            if (site && site->type == TOAD_NODE_THROW && site->data.throw_stmt.value) {
                err_val = toad_eval(site->data.throw_stmt.value, coro->frame);
                if (coro->frame->aborted) {
                    toad_value_destroy(&err_val);
                    vm_sync_budgets(caller, has_safe_point, loops_rem, nodes_rem);
                    caller->aborted = 1;
                    memcpy(caller->error_msg, coro->frame->error_msg, sizeof(caller->error_msg));
                    return -1;
                }
            }
        } else {
            err_val = vm_reg_to_value(regs[VM_A(ins)]);
        }
        if (chunk->num_try > 0) {
            uint16_t hidx = vm_coro_find_handler(chunk, cur_pc);
            if (hidx != UINT16_MAX) {
                uint16_t next_pc = 0;
                int urc = vm_coro_unwind_throw(coro, hidx, cur_pc, &err_val, &next_pc);
                if (urc < 0) {
                    vm_sync_budgets(caller, has_safe_point, loops_rem, nodes_rem);
                    caller->aborted = 1;
                    snprintf(caller->error_msg, sizeof(caller->error_msg), "Out of memory");
                    return -1;
                }
                if (urc == 1) {
                    pc = chunk->code + next_pc;
                    CVM_NEXT();
                }
            }
        }
        vm_sync_budgets(caller, has_safe_point, loops_rem, nodes_rem);
        const toad_node_t *site = vm_find_site(chunk, cur_pc);
        caller->flow = toad_FLOW_THROW;
        caller->error_line = site ? site->line : caller->last_line;
        caller->error_column = site ? site->column : caller->last_column;
        caller->error_value = toad_value_clone_to_env(err_val, caller);
        toad_value_destroy(&err_val);
        return -1;
    }
    CVM_CASE(UNWIND_JMP) {
        uint16_t cur_pc = (uint16_t)(pc - chunk->code - 1);
        uint16_t target_pc = (uint16_t)((int)(pc - chunk->code) + (int)VM_SBX(ins));
        uint16_t hidx = vm_coro_find_handler(chunk, cur_pc);
        uint16_t next_pc = target_pc;
        if (hidx != UINT16_MAX) {
            int urc = vm_coro_unwind_jump(coro, hidx, cur_pc, target_pc, &next_pc);
            if (urc < 0) {
                vm_sync_budgets(caller, has_safe_point, loops_rem, nodes_rem);
                caller->aborted = 1;
                snprintf(caller->error_msg, sizeof(caller->error_msg), "Out of memory");
                return -1;
            }
        }
        pc = chunk->code + next_pc;
        CVM_NEXT();
    }
    CVM_CASE(END_FINALLY) {
        uint16_t hidx = (uint16_t)VM_A(ins);
        if (VM_LIKELY(coro->pending_depth == 0 ||
                      coro->pending[coro->pending_depth - 1].handler_idx != hidx)) {
            CVM_NEXT();
        }
        toad_vm_pending_comp_t comp = coro->pending[--coro->pending_depth];
        const toad_vm_try_handler_t *h = &chunk->try_handlers[hidx];
        uint16_t next_pc = 0;
        if (comp.kind == VM_COMP_JUMP) {
            int urc = vm_coro_unwind_jump(coro, h->parent_idx, h->try_start,
                                          comp.target_pc, &next_pc);
            if (urc < 0) {
                vm_sync_budgets(caller, has_safe_point, loops_rem, nodes_rem);
                caller->aborted = 1;
                snprintf(caller->error_msg, sizeof(caller->error_msg), "Out of memory");
                return -1;
            }
            pc = chunk->code + next_pc;
            CVM_NEXT();
        }
        if (comp.kind == VM_COMP_RETURN) {
            int urc = vm_coro_unwind_return(coro, h->parent_idx, h->try_start,
                                            &comp.value, comp.from_gen_return, &next_pc);
            if (urc < 0) {
                vm_sync_budgets(caller, has_safe_point, loops_rem, nodes_rem);
                caller->aborted = 1;
                snprintf(caller->error_msg, sizeof(caller->error_msg), "Out of memory");
                return -1;
            }
            if (urc == 1) {
                pc = chunk->code + next_pc;
                CVM_NEXT();
            }
            vm_sync_budgets(caller, has_safe_point, loops_rem, nodes_rem);
            if (!comp.from_gen_return &&
                !vm_coro_check_return_value(chunk, contract, &comp.value, caller)) {
                toad_value_destroy(&comp.value);
                return -1;
            }
            coro->pc = chunk->code_count;
            *out = toad_value_clone_to_env(comp.value, caller);
            toad_value_destroy(&comp.value);
            return caller->aborted ? -1 : 1;
        }
        /* VM_COMP_THROW */
        int urc = vm_coro_unwind_throw(coro, h->parent_idx, h->try_start,
                                       &comp.value, &next_pc);
        if (urc < 0) {
            vm_sync_budgets(caller, has_safe_point, loops_rem, nodes_rem);
            caller->aborted = 1;
            snprintf(caller->error_msg, sizeof(caller->error_msg), "Out of memory");
            return -1;
        }
        if (urc == 1) {
            pc = chunk->code + next_pc;
            CVM_NEXT();
        }
        vm_sync_budgets(caller, has_safe_point, loops_rem, nodes_rem);
        caller->flow = toad_FLOW_THROW;
        caller->error_value = toad_value_clone_to_env(comp.value, caller);
        toad_value_destroy(&comp.value);
        return -1;
    }
    CVM_CASE(RETURN) {
        toad_reg_t rv = regs[VM_A(ins)];
        if (VM_UNLIKELY(chunk->num_try > 0)) {
            uint16_t cur_pc = (uint16_t)(pc - chunk->code - 1);
            uint16_t hidx = vm_coro_find_handler(chunk, cur_pc);
            if (hidx != UINT16_MAX) {
                toad_value_t rval = vm_reg_to_value(rv);
                uint16_t next_pc = 0;
                int urc = vm_coro_unwind_return(coro, hidx, cur_pc, &rval, 0, &next_pc);
                if (urc < 0) {
                    vm_sync_budgets(caller, has_safe_point, loops_rem, nodes_rem);
                    caller->aborted = 1;
                    snprintf(caller->error_msg, sizeof(caller->error_msg), "Out of memory");
                    return -1;
                }
                if (urc == 1) {
                    pc = chunk->code + next_pc;
                    CVM_NEXT();
                }
            }
        }
        toad_value_t rval = vm_reg_to_value(rv);
        if (VM_UNLIKELY(!vm_coro_check_return_value(chunk, contract, &rval, caller))) {
            if (shared_budget) { *io_loops_rem = loops_rem; *io_nodes_rem = nodes_rem; }
            vm_sync_budgets(caller, has_safe_point, loops_rem, nodes_rem);
            toad_value_destroy(&rval);
            return -1;
        }
        coro->pc = chunk->code_count;
        if (out_reg) {
            if (shared_budget) { *io_loops_rem = loops_rem; *io_nodes_rem = nodes_rem; }
            return 1;
        }
        vm_sync_budgets(caller, has_safe_point, loops_rem, nodes_rem);
        *out = rval;
        return 1;
    }
#if VM_USE_COMPUTED_GOTO
    cop_UNSUPPORTED:
#endif
    goto cfail_aborted;

    CVM_END()

cfail_node_limit:
    if (shared_budget) { *io_loops_rem = loops_rem; *io_nodes_rem = 0u; }
    vm_sync_budgets(caller, has_safe_point, loops_rem, nodes_rem);
    caller->curr_nodes = caller->max_nodes;
    caller->aborted = 1;
    snprintf(caller->error_msg, sizeof(caller->error_msg), "Node limit exceeded");
    return -1;

cfail_aborted:
    if (shared_budget) { *io_loops_rem = loops_rem; *io_nodes_rem = nodes_rem; }
    vm_sync_budgets(caller, has_safe_point, loops_rem, nodes_rem);
    return -1;

cfail_error: {
    uint32_t err_pc = (uint32_t)(pc - chunk->code - 1);
    if (chunk->num_try > 0) {
        uint16_t hidx = vm_coro_find_handler(chunk, (uint16_t)err_pc);
        if (hidx != UINT16_MAX) {
            toad_value_t err_val = toad_val_str(
                vstr_from_cstr(err_msg ? err_msg : "VM coroutine runtime error"));
            uint16_t next_pc = 0;
            int urc = vm_coro_unwind_throw(coro, hidx, (uint16_t)err_pc, &err_val, &next_pc);
            if (urc < 0) {
                if (shared_budget) { *io_loops_rem = loops_rem; *io_nodes_rem = nodes_rem; }
                vm_sync_budgets(caller, has_safe_point, loops_rem, nodes_rem);
                caller->aborted = 1;
                snprintf(caller->error_msg, sizeof(caller->error_msg), "Out of memory");
                return -1;
            }
            if (urc == 1) {
                pc = chunk->code + next_pc;
                CVM_NEXT();
            }
            toad_value_destroy(&err_val);
        }
    }
    const toad_node_t *site = vm_find_site(chunk, err_pc);
    if (shared_budget) { *io_loops_rem = loops_rem; *io_nodes_rem = nodes_rem; }
    vm_sync_budgets(caller, has_safe_point, loops_rem, nodes_rem);
    throw_error(caller, site, "%s", err_msg ? err_msg : "VM coroutine runtime error");
    return -1;
}
#undef CVM_NEXT
#undef CVM_CASE
#undef CVM_BEGIN
#undef CVM_END
#endif
}

int toad_vm_coro_step(toad_vm_coro_state_t *coro, toad_generator_action_t action,
                      toad_value_t input, const toad_type_t *contract,
                      toad_env_t *caller, toad_value_t *out) {
    return vm_coro_step_core(coro, action, input, contract, caller, out, NULL, NULL, NULL);
}
