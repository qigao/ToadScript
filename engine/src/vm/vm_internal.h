/**
 * @file vm_internal.h
 * @brief Lightweight register bytecode micro-VM internal definitions
 *
 * Compact 16-byte unboxed scalar register slots and 32-bit fixed-width
 * 3-address instructions (Lua 5.4 / Luau style) for hot loop subsets.
 * Bytecode chunks are allocated inside ast->arena and are immutable once built.
 */

#ifndef TOAD_VM_INTERNAL_H
#define TOAD_VM_INTERNAL_H

#include "../internal.h"
#include "../var_inline.h"
#include <toad/detail/grammar_gen.h>
#include <stdint.h>
#include <stddef.h>

#ifndef TOAD_VM_ENABLED
#define TOAD_VM_ENABLED 1
#endif

enum {
    TOAD_VM_MAX_REGS       = 128,
    TOAD_VM_MAX_EXT_VARS   = 32,
    TOAD_VM_MAX_VECS       = 16,
    TOAD_VM_MAX_OBJS       = 16,
    TOAD_VM_MAX_FIELDS     = 32,
    TOAD_VM_MAX_CONSTS     = 256,
    TOAD_VM_MAX_FOR_META   = 16,
    TOAD_VM_MAX_CODE       = 4096,
    TOAD_VM_MAX_PARAMS     = 8,
    TOAD_VM_MAX_CALLS      = 16,
    TOAD_VM_MAX_AWAIT_SITES = 32,
    TOAD_VM_MAX_TRY_HANDLERS = 16,
    TOAD_VM_MAX_CORO_UPVALS = 16,
    TOAD_VM_STACK_REGS     = 512,
    TOAD_VM_MAX_CALL_DEPTH = 128,
    TOAD_VM_OBJ_THIS       = 255
};

/* 16-byte unboxed scalar / read-only borrowed register slot (internal to VM;
 * public ABI remains 48B toad_value_t). TOAD_REG_MAP and TOAD_REG_STR are
 * non-owning views valid only for a single synchronous non-yielding VM call. */
typedef enum {
    TOAD_REG_NULL  = 0,
    TOAD_REG_BOOL  = 1,
    TOAD_REG_INT   = 2,
    TOAD_REG_NUM   = 3,
    TOAD_REG_MAP   = 4,   /* u.p = toad_map_storage_t*, flags: 1=OBJECT, 0=MAP */
    TOAD_REG_STR   = 5,   /* u.p = const char*, aux = len, flags: bit0=nul_term, bit1=no_inner_nul */
    TOAD_REG_UNSET = 255  /* Sentinel for not-yet-assigned outer variable */
} toad_reg_tag_t;

typedef struct {
    uint8_t tag;
    uint8_t flags;
    uint16_t pad2;
    uint32_t aux;
    union {
        int64_t i;
        double n;
        int64_t b;
        const void *p;
    } u;
} toad_reg_t;

#ifdef __cplusplus
static_assert(sizeof(toad_reg_t) == 16, "toad_reg_t must stay 16 bytes");
#else
_Static_assert(sizeof(toad_reg_t) == 16, "toad_reg_t must stay 16 bytes");
#endif

/* 32-bit fixed-width instruction encoding:
 *   iABC  : [ op:8 | A:8 | B:8 | C:8 ]
 *   iABx  : [ op:8 | A:8 | Bx:16 ]
 *   iAsBx : [ op:8 | A:8 | sBx:16 ]
 */
#define VM_OP(ins)   ((uint8_t)((ins) & 0xFFu))
#define VM_A(ins)    ((uint8_t)(((ins) >> 8) & 0xFFu))
#define VM_B(ins)    ((uint8_t)(((ins) >> 16) & 0xFFu))
#define VM_C(ins)    ((uint8_t)(((ins) >> 24) & 0xFFu))
#define VM_C_S8(ins) ((int8_t)((uint8_t)(((ins) >> 24) & 0xFFu)))
#define VM_BX(ins)   ((uint16_t)((ins) >> 16))
#define VM_SBX(ins)  ((int16_t)((uint16_t)((ins) >> 16)))

#define VM_INS_ABC(op, a, b, c) \
    ((uint32_t)(uint8_t)(op) | ((uint32_t)(uint8_t)(a) << 8) | \
     ((uint32_t)(uint8_t)(b) << 16) | ((uint32_t)(uint8_t)(c) << 24))
#define VM_INS_ABX(op, a, bx) \
    ((uint32_t)(uint8_t)(op) | ((uint32_t)(uint8_t)(a) << 8) | \
     ((uint32_t)(uint16_t)(bx) << 16))
#define VM_INS_ASBX(op, a, sbx) \
    ((uint32_t)(uint8_t)(op) | ((uint32_t)(uint8_t)(a) << 8) | \
     ((uint32_t)(uint16_t)(int16_t)(sbx) << 16))

typedef enum {
    /* Loads & moves */
    VM_OP_LOADK = 0,     /* A, Bx  : R[A] = K[Bx] */
    VM_OP_LOADI,         /* A, sBx : R[A] = INT((int64_t)sBx) */
    VM_OP_LOADNULL,      /* A      : R[A] = NULL */
    VM_OP_LOADBOOL,      /* A, B   : R[A] = BOOL(B != 0) */
    VM_OP_MOVE,          /* A, B   : R[A] = R[B] */

    /* Register-register arithmetic */
    VM_OP_ADD,           /* A, B, C : R[A] = R[B] + R[C] */
    VM_OP_SUB,           /* A, B, C : R[A] = R[B] - R[C] */
    VM_OP_MUL,           /* A, B, C : R[A] = R[B] * R[C] */
    VM_OP_DIV,           /* A, B, C : R[A] = R[B] / R[C] */
    VM_OP_MOD,           /* A, B, C : R[A] = R[B] % R[C] */
    VM_OP_POW,           /* A, B, C : R[A] = pow(R[B], R[C]) */

    /* Immediate / constant-RHS arithmetic */
    VM_OP_ADDI,          /* A, B, s8(C) : R[A] = R[B] + (int8_t)C */
    VM_OP_MULI,          /* A, B, s8(C) : R[A] = R[B] * (int8_t)C */
    VM_OP_ADDK,          /* A, B, C : R[A] = R[B] + K[C] */
    VM_OP_SUBK,          /* A, B, C : R[A] = R[B] - K[C] */
    VM_OP_MULK,          /* A, B, C : R[A] = R[B] * K[C] */
    VM_OP_DIVK,          /* A, B, C : R[A] = R[B] / K[C] */
    VM_OP_MODK,          /* A, B, C : R[A] = R[B] % K[C] */

    /* Unary */
    VM_OP_NEG,           /* A, B : R[A] = -R[B] */
    VM_OP_POS,           /* A, B : R[A] = +R[B] */
    VM_OP_NOT,           /* A, B : R[A] = !truthy(R[B]) */
    VM_OP_TOBOOL,        /* A, B : R[A] = BOOL(truthy(R[B])) */

    /* Value-producing comparisons */
    VM_OP_LT,            /* A, B, C : R[A] = BOOL(R[B] < R[C]) */
    VM_OP_LE,            /* A, B, C : R[A] = BOOL(R[B] <= R[C]) */
    VM_OP_EQ,            /* A, B, C : R[A] = BOOL(R[B] == R[C]) */
    VM_OP_NE,            /* A, B, C : R[A] = BOOL(R[B] != R[C]) */
    VM_OP_STRICT_EQ,     /* A, B, C : R[A] = BOOL(R[B] === R[C]) */
    VM_OP_STRICT_NE,     /* A, B, C : R[A] = BOOL(R[B] !== R[C]) */

    /* Control flow & fused compare-and-jump */
    VM_OP_JMP,           /* sBx       : pc += sBx */
    VM_OP_JUMPIF,        /* A, sBx    : if (truthy(R[A])) pc += sBx */
    VM_OP_JUMPIFNOT,     /* A, sBx    : if (!truthy(R[A])) pc += sBx */
    VM_OP_JMPNOTNULL,    /* A, sBx    : if (R[A].tag != NULL) pc += sBx */
    VM_OP_JGE_S,         /* A, B, s8(C) : if (!(R[A] < R[B])) pc += s8(C) */
    VM_OP_JGT_S,         /* A, B, s8(C) : if (!(R[A] <= R[B])) pc += s8(C) */
    VM_OP_JNE_S,         /* A, B, s8(C) : if (!(R[A] == R[B])) pc += s8(C) */
    VM_OP_JEQ_S,         /* A, B, s8(C) : if (R[A] == R[B]) pc += s8(C) */
    VM_OP_JGE_K,         /* A, B, s8(C) : if (!(R[A] < K[B])) pc += s8(C) */
    VM_OP_JGT_K,         /* A, B, s8(C) : if (!(R[A] <= K[B])) pc += s8(C) */
    VM_OP_JLE_K,         /* A, B, s8(C) : if (!(R[A] > K[B])) pc += s8(C) */
    VM_OP_JLT_K,         /* A, B, s8(C) : if (!(R[A] >= K[B])) pc += s8(C) */
    VM_OP_MODK_JNZ,      /* A, B, s8(C) : if ((R[A] % K[B]) != 0) pc += s8(C) */
    VM_OP_MODK_JZ,       /* A, B, s8(C) : if ((R[A] % K[B]) == 0) pc += s8(C) */
    VM_OP_JNZ_S,         /* A, sBx    : if (!(R[A] == 0)) pc += sBx */
    VM_OP_JZ_S,          /* A, sBx    : if (R[A] == 0) pc += sBx */

    /* Loop budget & Lua-style super-loop */
    VM_OP_LOOP_TICK,     /* A=0, Bx=nodes : check loop limit + node cost */
    VM_OP_LOOP_JMP,      /* A=nodes(u8), sBx=back_off : tick + unconditional jump */
    VM_OP_FORPREP_I,     /* A=meta, sBx=exit_off : init check + first tick */
    VM_OP_FORLOOP_I,     /* A=meta, sBx=back_off : step + bound + tick + jump */
    VM_OP_FOR_OF_NEXT,   /* A=dst_reg, sBx=exit_off : step VM generator / vector + tick */

    /* Vector fast indexing */
    VM_OP_VEC_GET_F,     /* A=dst, B=vec_idx, C=idx_reg */
    VM_OP_VEC_SET_F,     /* A=vec_idx, B=idx_reg, C=val_reg */
    VM_OP_VEC_ADD_F,     /* A=vec_idx, B=idx_reg, C=val_reg (vec[idx] += val, R[last] updated if needed) */

    /* Fast math builtins (pre-validated at VM entry prologue) */
    VM_OP_MATH1,         /* A=dst, B=arg, C=toad_fast_math_id_t */
    VM_OP_MATH_MIN,      /* A=dst, B=lhs, C=rhs */
    VM_OP_MATH_MAX,      /* A=dst, B=lhs, C=rhs */

    /* OOP inline-cached scalar field access */
    VM_OP_GETFIELD_IC,   /* A=dst, B=field_site_idx */
    VM_OP_SETFIELD_IC,   /* A=field_site_idx, B=val_reg */

    /* Closure scalar upvalue access */
    VM_OP_GETUPVAL,      /* A=dst, B=upval_idx */
    VM_OP_SETUPVAL,      /* A=upval_idx, B=val_reg */

    /* Flat CallInfo VM->VM function/method/super call */
    VM_OP_CALL_VM,       /* A=dst, B=call_site_idx, C=arg_base */

    /* Read-only borrowed map / object property & index reads */
    VM_OP_MAP_GET_K,     /* A=dst, B=obj_reg, C=const_str_idx : R[A] = map_get(R[B], K[C]) */
    VM_OP_MAP_INDEX,     /* A=dst, B=obj_reg, C=key_reg       : R[A] = map_get(R[B], R[C]) */

    /* Type & update validation, yield, exit */
    VM_OP_CHECK_NUM,     /* A=reg : verify INT or NUM (for ++/-- update) */
    VM_OP_CHECK_EXT_TYPE,/* A=val_reg, B=ext_idx : verify outer binding contract */
    VM_OP_CHECK_PRIM,    /* A=val_reg, B=prim_kind : verify local primitive contract */
    VM_OP_YIELD,         /* A=dst_reg (255=discard), B=val_reg : suspend coroutine */
    VM_OP_AWAIT_CALL,    /* A=dst_reg (255=discard), B=await_site_idx, C=arg_base */
    VM_OP_THROW,         /* A=val_reg (when B==0), B=mode (0=scalar reg, 1=eval site expr) */
    VM_OP_UNWIND_JMP,    /* A=0, sBx=offset : jump across try/finally boundaries */
    VM_OP_END_FINALLY,   /* A=handler_idx : complete pending unwind or fall through */
    VM_OP_RETURN,        /* A=val_reg : writeback + env->flow = RETURN */
    VM_OP_HALT,          /* A=last_reg : writeback + return R[A] */

    VM_OP_COUNT
} toad_vm_op_t;

typedef enum {
    VM_PRIM_ANY      = 0,
    VM_PRIM_NUMBER   = 1,
    VM_PRIM_INT      = 2,
    VM_PRIM_FLOAT    = 3,
    VM_PRIM_BOOL     = 4,
    VM_PRIM_VOID     = 5,
    VM_PRIM_STRING   = 6,
    VM_PRIM_CONTRACT = 7
} toad_vm_prim_t;

typedef struct {
    const char *name;
    uint16_t slot_depth;
    uint16_t slot_index;
    uint8_t reg;
    uint8_t is_read;
    uint8_t is_written;
    uint8_t pad;
} toad_vm_ext_var_t;

typedef struct {
    const char *name;
    uint16_t slot_depth;
    uint16_t slot_index;
    uint8_t is_written;
    uint8_t pad[3];
} toad_vm_vec_var_t;

typedef struct {
    int32_t step;
    uint16_t tick_nodes;
    uint8_t var_reg;
    uint8_t limit_reg;
    uint8_t op;         /* 0: <, 1: <=, 2: >, 3: >= */
    uint8_t pad[3];
} toad_vm_for_meta_t;

typedef struct {
    uint16_t pc;
    uint16_t pad;
    const toad_node_t *node;
} toad_vm_site_t;

typedef enum {
    VM_CALL_FREE   = 0,
    VM_CALL_METHOD = 1,
    VM_CALL_SUPER  = 2
} toad_vm_call_kind_t;

typedef struct {
    const char *name;
    uint16_t slot_depth;
    uint16_t slot_index;
    uint8_t is_written;
    uint8_t pad[3];
} toad_vm_obj_var_t;

typedef struct {
    const char *member;
    const toad_node_t *receiver_node;
    const toad_node_t *site;
    uint8_t obj_idx;      /* 0..num_objs-1 or TOAD_VM_OBJ_THIS */
    uint8_t is_read;
    uint8_t is_written;
    uint8_t pad;
} toad_vm_field_site_t;

typedef struct {
    const char *name;
    const toad_node_t *receiver_node;
    const toad_node_t *site;
    uint8_t argc;
    uint8_t is_self;
    uint8_t kind;         /* toad_vm_call_kind_t */
    uint8_t obj_idx;      /* for VM_CALL_METHOD: 0..num_objs-1 or TOAD_VM_OBJ_THIS */
} toad_vm_call_site_t;

typedef enum {
    VM_AWAIT_VAR         = 0,
    VM_AWAIT_FREE_CALL   = 1,
    VM_AWAIT_MEMBER_CALL = 2
} toad_vm_await_kind_t;

typedef struct {
    const toad_node_t *expr;
    const toad_node_t *site;
    uint8_t kind;         /* toad_vm_await_kind_t */
    uint8_t argc;
    uint8_t res_prim;     /* Expected scalar prim from await annotation, or VM_PRIM_ANY */
    uint8_t pad;
} toad_vm_await_site_t;

typedef struct {
    uint16_t try_start;   /* inclusive PC of try body */
    uint16_t try_end;     /* exclusive PC of try body */
    uint16_t catch_pc;    /* UINT16_MAX if no catch */
    uint16_t catch_end;   /* exclusive PC of catch body */
    uint16_t finally_pc;  /* UINT16_MAX if no finally */
    uint16_t finally_end; /* exclusive PC of finally body (after END_FINALLY) */
    uint16_t parent_idx;  /* enclosing handler index, or UINT16_MAX */
    uint16_t pad;
} toad_vm_try_handler_t;

typedef enum {
    VM_COMP_NORMAL = 0,
    VM_COMP_JUMP   = 1,
    VM_COMP_RETURN = 2,
    VM_COMP_THROW  = 3
} toad_vm_comp_kind_t;

typedef struct {
    uint8_t kind;            /* toad_vm_comp_kind_t */
    uint8_t from_gen_return; /* 1 when triggered by external generator.return() */
    uint16_t handler_idx;
    uint16_t target_pc;      /* destination PC for VM_COMP_JUMP */
    uint16_t pad;
    toad_value_t value;      /* owned value for VM_COMP_RETURN / VM_COMP_THROW */
} toad_vm_pending_comp_t;

typedef struct toad_bc_chunk_s {
    uint32_t *code;
    toad_reg_t *consts;
    toad_vm_ext_var_t *ext_vars;
    toad_vm_vec_var_t *vec_vars;
    toad_vm_obj_var_t *obj_vars;
    toad_vm_field_site_t *field_sites;
    toad_vm_for_meta_t *for_meta;
    toad_vm_site_t *sites;
    toad_vm_call_site_t *call_sites;
    toad_vm_await_site_t *await_sites;
    toad_vm_try_handler_t *try_handlers;
    const toad_node_t *root_node;
    const toad_type_t *ret_contract;
    const toad_type_t *param_contracts[TOAD_VM_MAX_PARAMS];
    const toad_node_t *param_sites[TOAD_VM_MAX_PARAMS];
    const char *param_names[TOAD_VM_MAX_PARAMS];
    uint32_t code_count;
    uint32_t init_nodes;
    uint32_t math_mask;     /* Bitmask of toad_fast_math_id_t used by chunk */
    uint16_t const_count;
    uint16_t site_count;
    uint16_t entry_nodes;   /* Static AST node cost on function entry */
    uint8_t num_regs;
    uint8_t num_ext;
    uint8_t num_vecs;
    uint8_t num_objs;
    uint8_t num_fields;
    uint8_t num_for_meta;
    uint8_t num_calls;
    uint8_t num_awaits;
    uint8_t num_try;
    uint8_t last_reg;
    uint8_t is_func;
    uint8_t is_method;
    uint8_t is_generator;
    uint8_t is_async_fn;
    uint8_t is_for_of;
    uint8_t is_generic;
    uint8_t param_count;
    uint8_t has_param_contracts;
    uint8_t ret_prim;
    uint8_t yield_prim;
    uint8_t send_prim;
    uint8_t param_prims[TOAD_VM_MAX_PARAMS];
} toad_bc_chunk_t;

typedef struct toad_vm_coro_state_s {
    const toad_bc_chunk_t *chunk;
    toad_env_t *frame;
    toad_vm_pending_comp_t *pending;
    uint32_t pc;
    uint8_t resume_dst; /* 255 when yielded/awaited result is discarded */
    uint8_t started;
    uint8_t num_regs;
    uint8_t pending_depth;
    uint8_t pending_cap;
    uint8_t pad[3];
    toad_reg_t regs[];
} toad_vm_coro_state_t;

static inline toad_reg_t vm_reg_null(void) {
    toad_reg_t r = { .tag = TOAD_REG_NULL };
    return r;
}

static inline toad_reg_t vm_reg_bool(int b) {
    toad_reg_t r = { .tag = TOAD_REG_BOOL, .u.b = b != 0 };
    return r;
}

static inline toad_reg_t vm_reg_int(int64_t i) {
    toad_reg_t r = { .tag = TOAD_REG_INT, .u.i = i };
    return r;
}

static inline toad_reg_t vm_reg_num(double n) {
    toad_reg_t r = { .tag = TOAD_REG_NUM, .u.n = n };
    return r;
}

static inline toad_reg_t vm_reg_map(const void *htab, uint8_t is_object) {
    toad_reg_t r = { .tag = TOAD_REG_MAP, .flags = is_object, .u.p = htab };
    return r;
}

static inline toad_reg_t vm_reg_str(const char *data, uint32_t len, uint8_t flags) {
    toad_reg_t r = { .tag = TOAD_REG_STR, .flags = flags, .aux = len, .u.p = data };
    return r;
}

static inline toad_value_t vm_reg_to_value(toad_reg_t r) {
    switch (r.tag) {
        case TOAD_REG_INT:  return toad_val_int(r.u.i);
        case TOAD_REG_NUM:  return toad_val_num(r.u.n);
        case TOAD_REG_BOOL: return toad_val_bool(r.u.b != 0);
        case TOAD_REG_MAP: {
            toad_value_t v = {
                .type = r.flags ? TOAD_VAL_OBJECT : TOAD_VAL_MAP,
                .ownership = TOAD_VALUE_BORROWED,
                .data.map.htab = (void *)r.u.p
            };
            return v;
        }
        case TOAD_REG_STR: {
            toad_value_t v = toad_val_str(vstr_from_buf((const char *)r.u.p, (size_t)r.aux));
            v.ownership = TOAD_VALUE_BORROWED;
            return v;
        }
        case TOAD_REG_NULL:
        default: {
            toad_value_t v = { .type = TOAD_VAL_NULL };
            return v;
        }
    }
}

static inline int vm_reg_from_value_ptr(const toad_value_t *v, toad_reg_t *out) {
    switch (v->type) {
        case TOAD_VAL_INTEGER: out->tag = TOAD_REG_INT;  out->flags = 0; out->aux = 0; out->u.i = v->data.integer; return 1;
        case TOAD_VAL_NUMBER:  out->tag = TOAD_REG_NUM;  out->flags = 0; out->aux = 0; out->u.n = v->data.number;  return 1;
        case TOAD_VAL_BOOL:    out->tag = TOAD_REG_BOOL; out->flags = 0; out->aux = 0; out->u.b = v->data.boolean != 0; return 1;
        case TOAD_VAL_NULL:    out->tag = TOAD_REG_NULL; out->flags = 0; out->aux = 0; out->u.i = 0; return 1;
        default: return 0;
    }
}

static inline int vm_reg_from_value_ro(const toad_value_t *v, toad_reg_t *out) {
    if (vm_reg_from_value_ptr(v, out)) return 1;
    if ((v->type == TOAD_VAL_OBJECT || v->type == TOAD_VAL_MAP) && v->data.map.htab) {
        out->tag = TOAD_REG_MAP;
        out->flags = (uint8_t)(v->type == TOAD_VAL_OBJECT);
        out->aux = 0;
        out->u.p = v->data.map.htab;
        return 1;
    }
    if (v->type == TOAD_VAL_STRING && v->data.string.len <= UINT32_MAX &&
        (v->data.string.len == 0 || v->data.string.data != NULL)) {
        out->tag = TOAD_REG_STR;
        out->flags = 0;
        out->aux = (uint32_t)v->data.string.len;
        out->u.p = v->data.string.len ? v->data.string.data : "";
        return 1;
    }
    return 0;
}

static inline int vm_reg_from_value(toad_value_t v, toad_reg_t *out) {
    return vm_reg_from_value_ptr(&v, out);
}

static inline int vm_classify_prim_contract(const toad_type_t *contract, uint8_t *out_prim) {
    if (!contract) {
        *out_prim = VM_PRIM_ANY;
        return 1;
    }
    if (contract->kind != TOAD_TYPE_NAME || contract->children || contract->result || !contract->name)
        return 0;
    const char *n = contract->name;
    if (n[0] == 'n' && strcmp(n, "number") == 0) { *out_prim = VM_PRIM_NUMBER; return 1; }
    if (n[0] == 's' && strcmp(n, "string") == 0) { *out_prim = VM_PRIM_STRING; return 1; }
    if (n[0] == 'i' && (strcmp(n, "int64") == 0 || strcmp(n, "int") == 0 || strcmp(n, "integer") == 0)) {
        *out_prim = VM_PRIM_INT; return 1;
    }
    if (n[0] == 'f' && strcmp(n, "float") == 0) { *out_prim = VM_PRIM_FLOAT; return 1; }
    if (n[0] == 'b' && (strcmp(n, "boolean") == 0 || strcmp(n, "bool") == 0)) {
        *out_prim = VM_PRIM_BOOL; return 1;
    }
    if ((n[0] == 'a' && strcmp(n, "any") == 0) || (n[0] == 'u' && strcmp(n, "unknown") == 0)) {
        *out_prim = VM_PRIM_ANY; return 1;
    }
    return 0;
}

static inline int vm_reg_tag_matches_prim(uint8_t prim, uint8_t tag) {
    switch (prim) {
        case VM_PRIM_ANY:    return 1;
        case VM_PRIM_NUMBER: return tag == TOAD_REG_INT || tag == TOAD_REG_NUM;
        case VM_PRIM_INT:    return tag == TOAD_REG_INT;
        case VM_PRIM_FLOAT:  return tag == TOAD_REG_NUM;
        case VM_PRIM_BOOL:   return tag == TOAD_REG_BOOL;
        case VM_PRIM_STRING: return tag == TOAD_REG_STR;
        default:             return 0;
    }
}

static inline int vm_reg_matches_prim(uint8_t prim, toad_reg_t r) {
    return vm_reg_tag_matches_prim(prim, r.tag);
}

enum {
    TOAD_VM_EPH_MAX_CODE   = 256,
    TOAD_VM_EPH_MAX_CONSTS = 32,
    TOAD_VM_EPH_MAX_EXT    = 8,
    TOAD_VM_EPH_MAX_META   = 4,
    TOAD_VM_EPH_MAX_SITES  = 64,
    TOAD_VM_EPH_MAX_CALLS  = 4
};

typedef struct {
    toad_bc_chunk_t chunk;
    uint32_t code[TOAD_VM_EPH_MAX_CODE];
    toad_reg_t consts[TOAD_VM_EPH_MAX_CONSTS];
    toad_vm_ext_var_t ext_vars[TOAD_VM_EPH_MAX_EXT];
    toad_vm_for_meta_t for_meta[TOAD_VM_EPH_MAX_META];
    toad_vm_site_t sites[TOAD_VM_EPH_MAX_SITES];
    toad_vm_call_site_t call_sites[TOAD_VM_EPH_MAX_CALLS];
} toad_vm_ephemeral_chunk_t;

int toad_vm_compile_ephemeral_func(toad_vm_ephemeral_chunk_t *out,
                                   const toad_node_t *body,
                                   toad_node_t **params, size_t argc,
                                   int allow_upvals);

const char *toad_math_fast_name(int id);

#endif /* TOAD_VM_INTERNAL_H */
