/**
 * @file vm_compile.c
 * @brief Single-pass AST admission and bytecode compiler for the micro-VM
 */

#include "vm_internal.h"
#include "../grammar/accessor.h"
#include <string.h>
#include <stdlib.h>

enum {
    VM_MAX_LOCALS      = 64,
    VM_MAX_LOOPS       = 16,
    VM_MAX_PATCHES     = 64,
    VM_MAX_SITES       = 512
};

typedef struct {
    const char *name;
    uint8_t reg;
    uint8_t scope_depth;
    uint8_t is_const;
    uint8_t is_uninitialized;
    uint8_t prim_contract;
} vm_local_t;

typedef struct {
    int break_patches[VM_MAX_PATCHES];
    int break_count;
    int continue_patches[VM_MAX_PATCHES];
    int continue_count;
    int continue_target;   /* >= 0 if known ahead of time, else patched later */
    uint16_t try_idx;      /* c->cur_try_idx at loop entry */
} vm_loop_ctx_t;

typedef struct {
    mem_pool_t *arena;
    int failed;

    uint32_t code[TOAD_VM_MAX_CODE];
    uint32_t code_count;

    toad_reg_t consts[TOAD_VM_MAX_CONSTS];
    uint16_t const_count;

    toad_vm_ext_var_t ext_vars[TOAD_VM_MAX_EXT_VARS];
    uint8_t ext_count;

    toad_vm_vec_var_t vec_vars[TOAD_VM_MAX_VECS];
    uint8_t vec_count;

    toad_vm_obj_var_t obj_vars[TOAD_VM_MAX_OBJS];
    uint8_t obj_count;

    toad_vm_field_site_t field_sites[TOAD_VM_MAX_FIELDS];
    uint8_t field_count;

    toad_vm_for_meta_t for_meta[TOAD_VM_MAX_FOR_META];
    uint8_t for_meta_count;

    toad_vm_site_t sites[VM_MAX_SITES];
    uint16_t site_count;

    toad_vm_call_site_t call_sites[TOAD_VM_MAX_CALLS];
    uint8_t call_count;

    toad_vm_await_site_t await_sites[TOAD_VM_MAX_AWAIT_SITES];
    uint8_t await_count;

    toad_vm_try_handler_t try_handlers[TOAD_VM_MAX_TRY_HANDLERS];
    uint8_t try_count;
    uint16_t cur_try_idx;

    uint8_t is_func;
    uint8_t is_method;
    uint8_t is_generator;
    uint8_t is_async_fn;
    uint8_t allow_await;
    uint8_t allow_try;
    uint8_t send_prim;
    uint8_t allow_upvals;
    const char *func_name;

    vm_local_t locals[VM_MAX_LOCALS];
    int local_count;
    int scope_depth;

    vm_loop_ctx_t loops[VM_MAX_LOOPS];
    int loop_depth;

    uint32_t math_mask;
    uint8_t reg_top;
    uint8_t max_regs;
    uint8_t last_reg;
} vm_compiler_t;

static int vm_emit(vm_compiler_t *c, uint32_t ins, const toad_node_t *site) {
    if (c->failed) return -1;
    if (c->code_count >= TOAD_VM_MAX_CODE) {
        c->failed = 1;
        return -1;
    }
    int pc = (int)c->code_count;
    c->code[c->code_count++] = ins;
    if (site) {
        if (c->site_count >= VM_MAX_SITES) {
            c->failed = 1;
            return -1;
        }
        c->sites[c->site_count].pc = (uint16_t)pc;
        c->sites[c->site_count].pad = 0;
        c->sites[c->site_count].node = site;
        c->site_count++;
    }
    return pc;
}

static uint8_t vm_alloc_reg(vm_compiler_t *c) {
    if (c->failed) return 0;
    if (c->reg_top >= TOAD_VM_MAX_REGS) {
        c->failed = 1;
        return 0;
    }
    uint8_t r = c->reg_top++;
    if (c->reg_top > c->max_regs) c->max_regs = c->reg_top;
    return r;
}

static int vm_add_const(vm_compiler_t *c, toad_reg_t val) {
    for (uint16_t i = 0; i < c->const_count; ++i) {
        if (c->consts[i].tag != val.tag) continue;
        if (val.tag == TOAD_REG_STR) {
            if (c->consts[i].aux == val.aux && c->consts[i].flags == val.flags &&
                (c->consts[i].u.p == val.u.p ||
                 (val.aux > 0 && memcmp(c->consts[i].u.p, val.u.p, val.aux) == 0)))
                return (int)i;
        } else if (c->consts[i].u.i == val.u.i) {
            return (int)i;
        }
    }
    if (c->const_count >= TOAD_VM_MAX_CONSTS) {
        c->failed = 1;
        return -1;
    }
    uint16_t idx = c->const_count++;
    c->consts[idx] = val;
    return (int)idx;
}

static void vm_patch_sbx(vm_compiler_t *c, int pc, int target_pc) {
    if (c->failed || pc < 0) return;
    int offset = target_pc - (pc + 1);
    if (offset < INT16_MIN || offset > INT16_MAX) {
        c->failed = 1;
        return;
    }
    uint32_t ins = c->code[pc];
    c->code[pc] = (ins & 0xFFFFu) | ((uint32_t)(uint16_t)(int16_t)offset << 16);
}

static int vm_find_local(const vm_compiler_t *c, const char *name) {
    for (int i = c->local_count - 1; i >= 0; --i) {
        if (strcmp(c->locals[i].name, name) == 0) return i;
    }
    return -1;
}

static int vm_find_ext_var(const vm_compiler_t *c, const char *name) {
    for (uint8_t i = 0; i < c->ext_count; ++i) {
        if (strcmp(c->ext_vars[i].name, name) == 0) return (int)i;
    }
    return -1;
}

static int vm_find_vec_var(const vm_compiler_t *c, const char *name) {
    for (uint8_t i = 0; i < c->vec_count; ++i) {
        if (strcmp(c->vec_vars[i].name, name) == 0) return (int)i;
    }
    return -1;
}

static int vm_find_obj_var(const vm_compiler_t *c, const char *name) {
    for (uint8_t i = 0; i < c->obj_count; ++i) {
        if (strcmp(c->obj_vars[i].name, name) == 0) return (int)i;
    }
    return -1;
}

static int vm_get_or_add_ext_var(vm_compiler_t *c, const char *name,
                                 uint16_t slot_depth, uint16_t slot_index,
                                 int is_read, int is_written) {
    if (c->failed || (c->is_func && !c->allow_upvals) || !name || !*name) {
        c->failed = 1;
        return -1;
    }
    if (vm_find_vec_var(c, name) >= 0 || vm_find_obj_var(c, name) >= 0) {
        c->failed = 1;
        return -1;
    }
    int idx = vm_find_ext_var(c, name);
    if (idx >= 0) {
        if (is_read) c->ext_vars[idx].is_read = 1;
        if (is_written) c->ext_vars[idx].is_written = 1;
        return idx;
    }
    uint8_t limit = (c->is_generator || c->is_async_fn)
                        ? (uint8_t)TOAD_VM_MAX_CORO_UPVALS
                        : (c->allow_upvals ? (uint8_t)TOAD_VM_EPH_MAX_EXT
                                           : (uint8_t)TOAD_VM_MAX_EXT_VARS);
    if (c->ext_count >= limit) { c->failed = 1; return -1; }
    idx = c->ext_count++;
    uint8_t reg = c->allow_upvals ? 0 : (uint8_t)(1 + idx);
    uint16_t adj_depth = (!c->is_func && slot_depth > (uint16_t)c->scope_depth)
                             ? (uint16_t)(slot_depth - (uint16_t)c->scope_depth)
                             : (c->is_func ? slot_depth : 0u);
    c->ext_vars[idx].name = name;
    c->ext_vars[idx].slot_depth = adj_depth;
    c->ext_vars[idx].slot_index = slot_index;
    c->ext_vars[idx].reg = reg;
    c->ext_vars[idx].is_read = (uint8_t)(is_read != 0);
    c->ext_vars[idx].is_written = (uint8_t)(is_written != 0);
    c->ext_vars[idx].pad = 0;
    return idx;
}

static int vm_get_or_add_vec_var(vm_compiler_t *c, const char *name,
                                 uint16_t slot_depth, uint16_t slot_index,
                                 int is_written) {
    if (c->failed || c->is_func || !name || !*name) { c->failed = 1; return -1; }
    if (vm_find_local(c, name) >= 0 || vm_find_ext_var(c, name) >= 0 ||
        vm_find_obj_var(c, name) >= 0) {
        c->failed = 1;
        return -1;
    }
    int idx = vm_find_vec_var(c, name);
    if (idx >= 0) {
        if (is_written) c->vec_vars[idx].is_written = 1;
        return idx;
    }
    if (c->vec_count >= TOAD_VM_MAX_VECS) { c->failed = 1; return -1; }
    idx = c->vec_count++;
    uint16_t adj_depth = (slot_depth > (uint16_t)c->scope_depth)
                             ? (uint16_t)(slot_depth - (uint16_t)c->scope_depth)
                             : 0u;
    c->vec_vars[idx].name = name;
    c->vec_vars[idx].slot_depth = adj_depth;
    c->vec_vars[idx].slot_index = slot_index;
    c->vec_vars[idx].is_written = (uint8_t)(is_written != 0);
    memset(c->vec_vars[idx].pad, 0, sizeof(c->vec_vars[idx].pad));
    return idx;
}

static int vm_get_or_add_obj_var(vm_compiler_t *c, const char *name,
                                 uint16_t slot_depth, uint16_t slot_index,
                                 int is_written) {
    if (c->failed || c->is_func || !name || !*name) { c->failed = 1; return -1; }
    if (vm_find_local(c, name) >= 0 || vm_find_ext_var(c, name) >= 0 ||
        vm_find_vec_var(c, name) >= 0) {
        c->failed = 1;
        return -1;
    }
    int idx = vm_find_obj_var(c, name);
    if (idx >= 0) {
        if (is_written) c->obj_vars[idx].is_written = 1;
        return idx;
    }
    if (c->obj_count >= TOAD_VM_MAX_OBJS) { c->failed = 1; return -1; }
    idx = c->obj_count++;
    uint16_t adj_depth = (slot_depth > (uint16_t)c->scope_depth)
                             ? (uint16_t)(slot_depth - (uint16_t)c->scope_depth)
                             : 0u;
    c->obj_vars[idx].name = name;
    c->obj_vars[idx].slot_depth = adj_depth;
    c->obj_vars[idx].slot_index = slot_index;
    c->obj_vars[idx].is_written = (uint8_t)(is_written != 0);
    memset(c->obj_vars[idx].pad, 0, sizeof(c->obj_vars[idx].pad));
    return idx;
}

static int vm_resolve_obj_receiver(vm_compiler_t *c, const toad_node_t *obj,
                                   int is_written, int *out_obj_idx) {
    if (c->failed || !obj) { c->failed = 1; return 0; }
    if (obj->type == TOAD_NODE_THIS) {
        if (!c->is_method) { c->failed = 1; return 0; }
        *out_obj_idx = TOAD_VM_OBJ_THIS;
        return 1;
    }
    if (obj->type == TOAD_NODE_VARIABLE && !toad_ambient_read(obj)) {
        int oidx = vm_get_or_add_obj_var(c, obj->data.variable.name,
                                         obj->slot_depth, obj->slot_index, is_written);
        if (oidx < 0) return 0;
        *out_obj_idx = oidx;
        return 1;
    }
    c->failed = 1;
    return 0;
}

static int vm_add_field_site(vm_compiler_t *c, uint8_t obj_idx, const char *member,
                             const toad_node_t *receiver_node, const toad_node_t *site,
                             int is_read, int is_written) {
    if (c->failed || !member || !*member) { c->failed = 1; return -1; }
    for (uint8_t i = 0; i < c->field_count; ++i) {
        if (c->field_sites[i].obj_idx == obj_idx &&
            strcmp(c->field_sites[i].member, member) == 0) {
            if (is_read) c->field_sites[i].is_read = 1;
            if (is_written) c->field_sites[i].is_written = 1;
            return (int)i;
        }
    }
    if (c->field_count >= TOAD_VM_MAX_FIELDS) { c->failed = 1; return -1; }
    uint8_t idx = c->field_count++;
    c->field_sites[idx].member = member;
    c->field_sites[idx].receiver_node = receiver_node;
    c->field_sites[idx].site = site;
    c->field_sites[idx].obj_idx = obj_idx;
    c->field_sites[idx].is_read = (uint8_t)(is_read != 0);
    c->field_sites[idx].is_written = (uint8_t)(is_written != 0);
    c->field_sites[idx].pad = 0;
    return (int)idx;
}

static int vm_reserve_local(vm_compiler_t *c, const char *name, int is_const,
                            const toad_type_t *annotation) {
    if (c->failed || !name || !*name) { c->failed = 1; return -1; }
    for (int i = c->local_count - 1; i >= 0 && c->locals[i].scope_depth == c->scope_depth; --i) {
        if (strcmp(c->locals[i].name, name) == 0) {
            c->failed = 1;
            return -1;
        }
    }
    uint8_t prim = VM_PRIM_ANY;
    if (!vm_classify_prim_contract(annotation, &prim)) {
        c->failed = 1;
        return -1;
    }
    if (c->local_count >= VM_MAX_LOCALS) { c->failed = 1; return -1; }
    uint8_t reg = vm_alloc_reg(c);
    if (c->failed) return -1;
    int idx = c->local_count++;
    c->locals[idx].name = name;
    c->locals[idx].reg = reg;
    c->locals[idx].scope_depth = (uint8_t)c->scope_depth;
    c->locals[idx].is_const = (uint8_t)(is_const != 0);
    c->locals[idx].is_uninitialized = 1;
    c->locals[idx].prim_contract = prim;
    return idx;
}

static int vm_add_call_site(vm_compiler_t *c, uint8_t kind, uint8_t obj_idx,
                            const char *name, uint8_t argc,
                            const toad_node_t *receiver_node,
                            const toad_node_t *site) {
    if (c->failed || !name || !*name) { c->failed = 1; return -1; }
    const toad_type_t *site_ta = site ? site->type_args : NULL;
    for (uint8_t i = 0; i < c->call_count; ++i) {
        const toad_type_t *prev_ta = c->call_sites[i].site ? c->call_sites[i].site->type_args : NULL;
        if (c->call_sites[i].kind == kind &&
            c->call_sites[i].obj_idx == obj_idx &&
            c->call_sites[i].argc == argc &&
            prev_ta == site_ta &&
            strcmp(c->call_sites[i].name, name) == 0)
            return (int)i;
    }
    if (c->call_count >= TOAD_VM_MAX_CALLS) { c->failed = 1; return -1; }
    uint8_t idx = c->call_count++;
    c->call_sites[idx].name = name;
    c->call_sites[idx].receiver_node = receiver_node;
    c->call_sites[idx].site = site;
    c->call_sites[idx].argc = argc;
    c->call_sites[idx].is_self = (uint8_t)(kind == VM_CALL_FREE && c->is_func &&
                                           !c->is_method && c->func_name &&
                                           strcmp(c->func_name, name) == 0);
    c->call_sites[idx].kind = kind;
    c->call_sites[idx].obj_idx = obj_idx;
    return (int)idx;
}

static int vm_lookup_math_id(const char *name, size_t argc) {
    if (!name) return -1;
    if (argc == 1) {
        switch (name[0]) {
            case 's':
                if (strcmp(name, "sin") == 0)  return TOAD_FAST_MATH_SIN;
                if (strcmp(name, "sqrt") == 0) return TOAD_FAST_MATH_SQRT;
                break;
            case 'c':
                if (strcmp(name, "cos") == 0)  return TOAD_FAST_MATH_COS;
                if (strcmp(name, "ceil") == 0) return TOAD_FAST_MATH_CEIL;
                break;
            case 't':
                if (strcmp(name, "tan") == 0)  return TOAD_FAST_MATH_TAN;
                break;
            case 'a':
                if (strcmp(name, "abs") == 0)  return TOAD_FAST_MATH_ABS;
                break;
            case 'e':
                if (strcmp(name, "exp") == 0)  return TOAD_FAST_MATH_EXP;
                break;
            case 'l':
                if (strcmp(name, "log") == 0)  return TOAD_FAST_MATH_LOG;
                break;
            case 'f':
                if (strcmp(name, "floor") == 0) return TOAD_FAST_MATH_FLOOR;
                break;
            case 'r':
                if (strcmp(name, "round") == 0) return TOAD_FAST_MATH_ROUND;
                break;
            default:
                break;
        }
    } else if (argc == 2) {
        if (name[0] == 'm') {
            if (strcmp(name, "min") == 0) return TOAD_FAST_MATH_MIN;
            if (strcmp(name, "max") == 0) return TOAD_FAST_MATH_MAX;
        }
    }
    return -1;
}

static uint32_t vm_count_ast_nodes(const toad_node_t *node) {
    if (!node) return 0;
    uint32_t n = 1;
    switch (node->type) {
        case TOAD_NODE_BINARY_OP:
            n += vm_count_ast_nodes(node->data.binary.left);
            n += vm_count_ast_nodes(node->data.binary.right);
            break;
        case TOAD_NODE_ASSIGNMENT:
        case TOAD_NODE_CONSTANT_DECL:
            n += vm_count_ast_nodes(node->data.assignment.value);
            break;
        case TOAD_NODE_IF:
            n += vm_count_ast_nodes(node->data.if_stmt.condition);
            n += vm_count_ast_nodes(node->data.if_stmt.if_branch);
            n += vm_count_ast_nodes(node->data.if_stmt.else_branch);
            break;
        case TOAD_NODE_BLOCK:
            for (size_t i = 0; i < node->data.block.count; ++i)
                n += vm_count_ast_nodes(node->data.block.statements[i]);
            break;
        case TOAD_NODE_FUNCTION_CALL:
            for (size_t i = 0; i < node->data.function.arg_count; ++i)
                n += vm_count_ast_nodes(node->data.function.args[i]);
            break;
        case TOAD_NODE_INDEX:
            n += vm_count_ast_nodes(node->data.index_access.array);
            n += vm_count_ast_nodes(node->data.index_access.index);
            break;
        case TOAD_NODE_INDEX_SET:
            n += vm_count_ast_nodes(node->data.index_access.array);
            n += vm_count_ast_nodes(node->data.index_access.index);
            n += vm_count_ast_nodes(node->data.index_access.value);
            break;
        case TOAD_NODE_MEMBER_ACCESS:
            n += vm_count_ast_nodes(node->data.member_access.object);
            break;
        case TOAD_NODE_MEMBER_SET:
            n += vm_count_ast_nodes(node->data.member_set.object);
            n += vm_count_ast_nodes(node->data.member_set.value);
            break;
        case TOAD_NODE_MEMBER_CALL:
            n += vm_count_ast_nodes(node->data.member_call.object);
            for (size_t i = 0; i < node->data.member_call.arg_count; ++i)
                n += vm_count_ast_nodes(node->data.member_call.args[i]);
            break;
        case TOAD_NODE_SUPER:
            for (size_t i = 0; i < node->data.super_expr.arg_count; ++i)
                n += vm_count_ast_nodes(node->data.super_expr.args[i]);
            break;
        case TOAD_NODE_FLOW:
            n += vm_count_ast_nodes(node->data.flow.value);
            break;
        case TOAD_NODE_YIELD:
            n += vm_count_ast_nodes(node->data.yield_expr.value);
            break;
        case TOAD_NODE_THROW:
            n += vm_count_ast_nodes(node->data.throw_stmt.value);
            break;
        case TOAD_NODE_TRY_CATCH:
            n += vm_count_ast_nodes(node->data.try_catch.try_body);
            n += vm_count_ast_nodes(node->data.try_catch.catch_body);
            n += vm_count_ast_nodes(node->data.try_catch.finally_body);
            break;
        default:
            break;
    }
    return n;
}

/* Check whether a variable name is assigned/declared anywhere inside node. */
static int vm_var_modified_in(const toad_node_t *node, const char *name) {
    if (!node || !name) return 0;
    switch (node->type) {
        case TOAD_NODE_ASSIGNMENT:
        case TOAD_NODE_CONSTANT_DECL:
            if (node->data.assignment.name && strcmp(node->data.assignment.name, name) == 0)
                return 1;
            return vm_var_modified_in(node->data.assignment.value, name);
        case TOAD_NODE_BINARY_OP:
            return vm_var_modified_in(node->data.binary.left, name) ||
                   vm_var_modified_in(node->data.binary.right, name);
        case TOAD_NODE_IF:
            return vm_var_modified_in(node->data.if_stmt.condition, name) ||
                   vm_var_modified_in(node->data.if_stmt.if_branch, name) ||
                   vm_var_modified_in(node->data.if_stmt.else_branch, name);
        case TOAD_NODE_WHILE:
            return vm_var_modified_in(node->data.while_loop.condition, name) ||
                   vm_var_modified_in(node->data.while_loop.body, name);
        case TOAD_NODE_FOR:
            return vm_var_modified_in(node->data.for_loop.init, name) ||
                   vm_var_modified_in(node->data.for_loop.condition, name) ||
                   vm_var_modified_in(node->data.for_loop.post, name) ||
                   vm_var_modified_in(node->data.for_loop.body, name);
        case TOAD_NODE_BLOCK:
            for (size_t i = 0; i < node->data.block.count; ++i)
                if (vm_var_modified_in(node->data.block.statements[i], name)) return 1;
            return 0;
        case TOAD_NODE_FUNCTION_CALL:
            for (size_t i = 0; i < node->data.function.arg_count; ++i)
                if (vm_var_modified_in(node->data.function.args[i], name)) return 1;
            return 0;
        case TOAD_NODE_INDEX:
            return vm_var_modified_in(node->data.index_access.array, name) ||
                   vm_var_modified_in(node->data.index_access.index, name);
        case TOAD_NODE_INDEX_SET:
            return vm_var_modified_in(node->data.index_access.array, name) ||
                   vm_var_modified_in(node->data.index_access.index, name) ||
                   vm_var_modified_in(node->data.index_access.value, name);
        case TOAD_NODE_MEMBER_ACCESS:
            return vm_var_modified_in(node->data.member_access.object, name);
        case TOAD_NODE_MEMBER_SET:
            return vm_var_modified_in(node->data.member_set.object, name) ||
                   vm_var_modified_in(node->data.member_set.value, name);
        case TOAD_NODE_MEMBER_CALL:
            if (vm_var_modified_in(node->data.member_call.object, name)) return 1;
            for (size_t i = 0; i < node->data.member_call.arg_count; ++i)
                if (vm_var_modified_in(node->data.member_call.args[i], name)) return 1;
            return 0;
        case TOAD_NODE_SUPER:
            for (size_t i = 0; i < node->data.super_expr.arg_count; ++i)
                if (vm_var_modified_in(node->data.super_expr.args[i], name)) return 1;
            return 0;
        case TOAD_NODE_FLOW:
            return vm_var_modified_in(node->data.flow.value, name);
        case TOAD_NODE_YIELD:
            return vm_var_modified_in(node->data.yield_expr.value, name);
        case TOAD_NODE_THROW:
            return vm_var_modified_in(node->data.throw_stmt.value, name);
        case TOAD_NODE_TRY_CATCH:
            return vm_var_modified_in(node->data.try_catch.try_body, name) ||
                   vm_var_modified_in(node->data.try_catch.catch_body, name) ||
                   vm_var_modified_in(node->data.try_catch.finally_body, name);
        default:
            return 0;
    }
}

static int vm_var_referenced_in(const toad_node_t *node, const char *name) {
    if (!node || !name) return 0;
    switch (node->type) {
        case TOAD_NODE_VARIABLE:
            return node->data.variable.name && strcmp(node->data.variable.name, name) == 0;
        case TOAD_NODE_ASSIGNMENT:
        case TOAD_NODE_CONSTANT_DECL:
            if (node->data.assignment.name && strcmp(node->data.assignment.name, name) == 0)
                return 1;
            return vm_var_referenced_in(node->data.assignment.value, name);
        case TOAD_NODE_BINARY_OP:
            return vm_var_referenced_in(node->data.binary.left, name) ||
                   vm_var_referenced_in(node->data.binary.right, name);
        case TOAD_NODE_IF:
            return vm_var_referenced_in(node->data.if_stmt.condition, name) ||
                   vm_var_referenced_in(node->data.if_stmt.if_branch, name) ||
                   vm_var_referenced_in(node->data.if_stmt.else_branch, name);
        case TOAD_NODE_WHILE:
            return vm_var_referenced_in(node->data.while_loop.condition, name) ||
                   vm_var_referenced_in(node->data.while_loop.body, name);
        case TOAD_NODE_FOR:
            return vm_var_referenced_in(node->data.for_loop.init, name) ||
                   vm_var_referenced_in(node->data.for_loop.condition, name) ||
                   vm_var_referenced_in(node->data.for_loop.post, name) ||
                   vm_var_referenced_in(node->data.for_loop.body, name);
        case TOAD_NODE_BLOCK:
            for (size_t i = 0; i < node->data.block.count; ++i)
                if (vm_var_referenced_in(node->data.block.statements[i], name)) return 1;
            return 0;
        case TOAD_NODE_FUNCTION_CALL:
            if (node->data.function.name && strcmp(node->data.function.name, name) == 0)
                return 1;
            if (vm_var_referenced_in(node->data.function.callee, name)) return 1;
            for (size_t i = 0; i < node->data.function.arg_count; ++i)
                if (vm_var_referenced_in(node->data.function.args[i], name)) return 1;
            return 0;
        case TOAD_NODE_MEMBER_CALL:
            if (vm_var_referenced_in(node->data.member_call.object, name)) return 1;
            for (size_t i = 0; i < node->data.member_call.arg_count; ++i)
                if (vm_var_referenced_in(node->data.member_call.args[i], name)) return 1;
            return 0;
        case TOAD_NODE_MEMBER_ACCESS:
            return vm_var_referenced_in(node->data.member_access.object, name);
        case TOAD_NODE_MEMBER_SET:
            return vm_var_referenced_in(node->data.member_set.object, name) ||
                   vm_var_referenced_in(node->data.member_set.value, name);
        case TOAD_NODE_INDEX:
            return vm_var_referenced_in(node->data.index_access.array, name) ||
                   vm_var_referenced_in(node->data.index_access.index, name);
        case TOAD_NODE_INDEX_SET:
            return vm_var_referenced_in(node->data.index_access.array, name) ||
                   vm_var_referenced_in(node->data.index_access.index, name) ||
                   vm_var_referenced_in(node->data.index_access.value, name);
        case TOAD_NODE_FLOW:
            return vm_var_referenced_in(node->data.flow.value, name);
        case TOAD_NODE_YIELD:
            return vm_var_referenced_in(node->data.yield_expr.value, name);
        case TOAD_NODE_THROW:
            return vm_var_referenced_in(node->data.throw_stmt.value, name);
        case TOAD_NODE_TRY_CATCH:
            return vm_var_referenced_in(node->data.try_catch.try_body, name) ||
                   vm_var_referenced_in(node->data.try_catch.catch_body, name) ||
                   vm_var_referenced_in(node->data.try_catch.finally_body, name);
        default:
            /* Conservatively assume unknown node types might reference name. */
            return 1;
    }
}

static inline int vm_is_await_node(const toad_node_t *node) {
    return node && node->type == TOAD_NODE_FUNCTION_CALL &&
           !node->data.function.callee && !node->optional_chain &&
           node->data.function.name &&
           strcmp(node->data.function.name, "await") == 0 &&
           node->data.function.arg_count == 1;
}

static int vm_add_await_site(vm_compiler_t *c, uint8_t kind, const toad_node_t *expr,
                             const toad_node_t *site, uint8_t argc, uint8_t res_prim) {
    if (c->failed || !expr || !site) { c->failed = 1; return -1; }
    if (c->await_count >= TOAD_VM_MAX_AWAIT_SITES) { c->failed = 1; return -1; }
    uint8_t idx = c->await_count++;
    c->await_sites[idx].expr = expr;
    c->await_sites[idx].site = site;
    c->await_sites[idx].kind = kind;
    c->await_sites[idx].argc = argc;
    c->await_sites[idx].res_prim = res_prim;
    c->await_sites[idx].pad = 0;
    return (int)idx;
}

static void vm_compile_await(vm_compiler_t *c, const toad_node_t *node,
                             int want_val, uint8_t dst);

/* Forward declarations */
static void vm_compile_expr(vm_compiler_t *c, const toad_node_t *node, uint8_t dst);
static uint8_t vm_compile_operand(vm_compiler_t *c, const toad_node_t *node, int *is_temp);
static void vm_compile_stmt(vm_compiler_t *c, const toad_node_t *node, int want_val, uint8_t dst);

/* Extract scalar constant from literal node; returns 1 if literal scalar. */
static int vm_node_scalar_const(const toad_node_t *node, toad_reg_t *out) {
    if (!node) return 0;
    if (node->type == TOAD_NODE_INTEGER) {
        *out = vm_reg_int(node->data.integer);
        return 1;
    }
    if (node->type == TOAD_NODE_NUMBER) {
        if (node->inferred_type == TOAD_VAL_BOOL)
            *out = vm_reg_bool(node->data.number != 0.0);
        else
            *out = vm_reg_num(node->data.number);
        return 1;
    }
    if (node->type == TOAD_NODE_NULL) {
        *out = vm_reg_null();
        return 1;
    }
    return 0;
}

static void vm_emit_load_const(vm_compiler_t *c, uint8_t dst, toad_reg_t val) {
    if (val.tag == TOAD_REG_INT && val.u.i >= INT16_MIN && val.u.i <= INT16_MAX) {
        vm_emit(c, VM_INS_ASBX(VM_OP_LOADI, dst, (int16_t)val.u.i), NULL);
        return;
    }
    if (val.tag == TOAD_REG_NULL) {
        vm_emit(c, VM_INS_ABC(VM_OP_LOADNULL, dst, 0, 0), NULL);
        return;
    }
    if (val.tag == TOAD_REG_BOOL) {
        vm_emit(c, VM_INS_ABC(VM_OP_LOADBOOL, dst, val.u.b ? 1 : 0, 0), NULL);
        return;
    }
    int kidx = vm_add_const(c, val);
    if (kidx >= 0) vm_emit(c, VM_INS_ABX(VM_OP_LOADK, dst, (uint16_t)kidx), NULL);
}

/* Returns register holding node's value (either an existing variable register
 * directly, or a freshly allocated temp register with *is_temp = 1). */
static uint8_t vm_compile_operand(vm_compiler_t *c, const toad_node_t *node, int *is_temp) {
    *is_temp = 0;
    if (c->failed || !node) { c->failed = 1; return 0; }
    if (node->type == TOAD_NODE_VARIABLE) {
        if (toad_ambient_read(node)) { c->failed = 1; return 0; }
        const char *name = node->data.variable.name;
        int lidx = vm_find_local(c, name);
        if (lidx >= 0) {
            if (c->locals[lidx].is_uninitialized) { c->failed = 1; return 0; }
            return c->locals[lidx].reg;
        }
        int eidx = vm_get_or_add_ext_var(c, name, node->slot_depth, node->slot_index, 1, 0);
        if (eidx < 0) return 0;
        if (c->allow_upvals) {
            uint8_t tmp = vm_alloc_reg(c);
            *is_temp = 1;
            vm_emit(c, VM_INS_ABC(VM_OP_GETUPVAL, tmp, (uint8_t)eidx, 0), node);
            return tmp;
        }
        return c->ext_vars[eidx].reg;
    }
    uint8_t tmp = vm_alloc_reg(c);
    *is_temp = 1;
    vm_compile_expr(c, node, tmp);
    return tmp;
}

static int vm_expr_always_numeric(const toad_node_t *node) {
    if (!node) return 0;
    switch (node->type) {
        case TOAD_NODE_INTEGER:
            return 1;
        case TOAD_NODE_NUMBER:
            return node->inferred_type != TOAD_VAL_BOOL;
        case TOAD_NODE_BINARY_OP: {
            int op = node->data.binary.op;
            return op == toad_TOKEN_PLUS || op == toad_TOKEN_MINUS ||
                   op == toad_TOKEN_MULTIPLY || op == toad_TOKEN_DIVIDE ||
                   op == toad_TOKEN_MOD || op == toad_TOKEN_POWER;
        }
        case TOAD_NODE_FUNCTION_CALL:
            return !node->data.function.callee &&
                   vm_lookup_math_id(node->data.function.name, node->data.function.arg_count) >= 0;
        default:
            return 0;
    }
}

static int vm_expr_may_clobber_dst_early(const toad_node_t *node) {
    if (!node) return 0;
    if (node->type == TOAD_NODE_BINARY_OP) {
        int op = node->data.binary.op;
        return op == toad_TOKEN_AND || op == toad_TOKEN_OR || op == toad_TOKEN_NULLISH;
    }
    return 0;
}

static void vm_compile_assignment(vm_compiler_t *c, const toad_node_t *node,
                                  int want_val, uint8_t dst) {
    if (c->failed) return;
    if (toad_conditional_update(node->update)) { c->failed = 1; return; }
    const char *name = node->data.assignment.name;
    if (!name || !*name) { c->failed = 1; return; }

    int decl = node->data.assignment.declaration;
    int is_const_decl = (node->type == TOAD_NODE_CONSTANT_DECL);

    if (decl == toad_TOKEN_VAR) {
        c->failed = 1;
        return;
    }

    int target_local = -1;
    int target_ext = -1;
    uint8_t target_reg = 0;

    if (decl == toad_TOKEN_LET || decl == toad_TOKEN_CONST || is_const_decl) {
        target_local = vm_find_local(c, name);
        if (target_local < 0 || c->locals[target_local].scope_depth != c->scope_depth) {
            target_local = vm_reserve_local(c, name, is_const_decl || decl == toad_TOKEN_CONST,
                                            node->annotation);
            if (target_local < 0) return;
        }
        target_reg = c->locals[target_local].reg;
        /* Evaluate RHS BEFORE marking local initialized (preserves TDZ on self-reference) */
        uint8_t saved_top = c->reg_top;
        uint8_t val_reg = target_reg;
        vm_compile_expr(c, node->data.assignment.value, val_reg);
        c->reg_top = saved_top;
        if (c->locals[target_local].prim_contract != VM_PRIM_ANY &&
            !(c->locals[target_local].prim_contract == VM_PRIM_NUMBER &&
              vm_expr_always_numeric(node->data.assignment.value))) {
            vm_emit(c, VM_INS_ABC(VM_OP_CHECK_PRIM, val_reg,
                                  c->locals[target_local].prim_contract, 0), node);
        }
        c->locals[target_local].is_uninitialized = 0;
        if (want_val && dst != target_reg)
            vm_emit(c, VM_INS_ABC(VM_OP_MOVE, dst, target_reg, 0), NULL);
        return;
    }

    /* Non-declaration assignment */
    if (node->annotation) { c->failed = 1; return; }

    target_local = vm_find_local(c, name);
    if (target_local >= 0) {
        if (c->locals[target_local].is_uninitialized || c->locals[target_local].is_const ||
            c->locals[target_local].prim_contract == VM_PRIM_CONTRACT) {
            c->failed = 1;
            return;
        }
        target_reg = c->locals[target_local].reg;
    } else {
        target_ext = vm_get_or_add_ext_var(c, name, node->slot_depth, node->slot_index,
                                           node->update != TOAD_UPDATE_NONE, 1);
        if (target_ext < 0) return;
        if (c->allow_upvals) {
            uint8_t saved_top = c->reg_top;
            if (node->update == TOAD_UPDATE_PREFIX || node->update == TOAD_UPDATE_POSTFIX) {
                uint8_t old_r = vm_alloc_reg(c);
                vm_emit(c, VM_INS_ABC(VM_OP_GETUPVAL, old_r, (uint8_t)target_ext, 0), node);
                vm_emit(c, VM_INS_ABC(VM_OP_CHECK_NUM, old_r, 0, 0), node);
                uint8_t new_r = vm_alloc_reg(c);
                vm_compile_expr(c, node->data.assignment.value, new_r);
                vm_emit(c, VM_INS_ABC(VM_OP_SETUPVAL, (uint8_t)target_ext, new_r, 0), node);
                if (want_val) {
                    uint8_t out_r = (node->update == TOAD_UPDATE_POSTFIX) ? old_r : new_r;
                    if (dst != out_r)
                        vm_emit(c, VM_INS_ABC(VM_OP_MOVE, dst, out_r, 0), NULL);
                }
            } else {
                int vtmp = 0;
                uint8_t val_r = vm_compile_operand(c, node->data.assignment.value, &vtmp);
                vm_emit(c, VM_INS_ABC(VM_OP_SETUPVAL, (uint8_t)target_ext, val_r, 0), node);
                if (want_val && dst != val_r)
                    vm_emit(c, VM_INS_ABC(VM_OP_MOVE, dst, val_r, 0), NULL);
            }
            c->reg_top = saved_top;
            return;
        }
        target_reg = c->ext_vars[target_ext].reg;
    }

    /* Prefix / Postfix ++ / -- */
    if (node->update == TOAD_UPDATE_PREFIX || node->update == TOAD_UPDATE_POSTFIX) {
        vm_emit(c, VM_INS_ABC(VM_OP_CHECK_NUM, target_reg, 0, 0), node);
        uint8_t saved_top = c->reg_top;
        if (want_val && node->update == TOAD_UPDATE_POSTFIX) {
            if (dst != target_reg) {
                vm_emit(c, VM_INS_ABC(VM_OP_MOVE, dst, target_reg, 0), NULL);
            } else {
                c->failed = 1;
                return;
            }
        }
        vm_compile_expr(c, node->data.assignment.value, target_reg);
        c->reg_top = saved_top;
        if (target_local >= 0 && c->locals[target_local].prim_contract != VM_PRIM_ANY &&
            !(c->locals[target_local].prim_contract == VM_PRIM_NUMBER &&
              vm_expr_always_numeric(node->data.assignment.value)))
            vm_emit(c, VM_INS_ABC(VM_OP_CHECK_PRIM, target_reg,
                                  c->locals[target_local].prim_contract, 0), node);
        else if (target_ext >= 0 && !vm_expr_always_numeric(node->data.assignment.value))
            vm_emit(c, VM_INS_ABC(VM_OP_CHECK_EXT_TYPE, target_reg, (uint8_t)target_ext, 0), node);
        if (want_val && node->update == TOAD_UPDATE_PREFIX && dst != target_reg)
            vm_emit(c, VM_INS_ABC(VM_OP_MOVE, dst, target_reg, 0), NULL);
        return;
    }

    uint8_t saved_top = c->reg_top;
    int always_num = vm_expr_always_numeric(node->data.assignment.value);
    if (vm_expr_may_clobber_dst_early(node->data.assignment.value) ||
        (!always_num && target_ext >= 0)) {
        uint8_t tmp = vm_alloc_reg(c);
        vm_compile_expr(c, node->data.assignment.value, tmp);
        if (target_local >= 0 && c->locals[target_local].prim_contract != VM_PRIM_ANY)
            vm_emit(c, VM_INS_ABC(VM_OP_CHECK_PRIM, tmp,
                                  c->locals[target_local].prim_contract, 0), node);
        else if (target_ext >= 0 && !always_num)
            vm_emit(c, VM_INS_ABC(VM_OP_CHECK_EXT_TYPE, tmp, (uint8_t)target_ext, 0), node);
        vm_emit(c, VM_INS_ABC(VM_OP_MOVE, target_reg, tmp, 0), NULL);
    } else {
        vm_compile_expr(c, node->data.assignment.value, target_reg);
        if (target_local >= 0 && c->locals[target_local].prim_contract != VM_PRIM_ANY &&
            !(c->locals[target_local].prim_contract == VM_PRIM_NUMBER && always_num))
            vm_emit(c, VM_INS_ABC(VM_OP_CHECK_PRIM, target_reg,
                                  c->locals[target_local].prim_contract, 0), node);
    }
    c->reg_top = saved_top;
    if (want_val && dst != target_reg)
        vm_emit(c, VM_INS_ABC(VM_OP_MOVE, dst, target_reg, 0), NULL);
}

static int vm_expr_always_double(const toad_node_t *node) {
    if (!node) return 0;
    if (node->type == TOAD_NODE_NUMBER && node->inferred_type != TOAD_VAL_BOOL) return 1;
    if (node->type == TOAD_NODE_INDEX) return 1;
    if (node->type == TOAD_NODE_FUNCTION_CALL)
        return !node->data.function.callee &&
               vm_lookup_math_id(node->data.function.name, node->data.function.arg_count) >= 0;
    if (node->type == TOAD_NODE_BINARY_OP) {
        if (node->data.binary.op == toad_TOKEN_POWER) return 1;
        return vm_expr_always_double(node->data.binary.left) ||
               vm_expr_always_double(node->data.binary.right);
    }
    return 0;
}

static void vm_compile_index_set(vm_compiler_t *c, const toad_node_t *node,
                                 int want_val, uint8_t dst) {
    if (c->failed) return;
    if (toad_conditional_update(node->update) || node->update != TOAD_UPDATE_NONE) {
        c->failed = 1;
        return;
    }
    const toad_node_t *arr = node->data.index_access.array;
    if (!arr || arr->type != TOAD_NODE_VARIABLE || toad_ambient_read(arr)) {
        c->failed = 1;
        return;
    }
    int op = node->data.index_access.op;
    if (op != 0 && op != toad_TOKEN_PLUS) {
        c->failed = 1;
        return;
    }
    if (op == 0 && !vm_expr_always_double(node->data.index_access.value)) {
        /* Plain indexed writes with non-double RHS can trigger vector->list promotion;
         * keep those in the AST evaluator for exact semantics. */
        c->failed = 1;
        return;
    }
    int vidx = vm_get_or_add_vec_var(c, arr->data.variable.name,
                                     arr->slot_depth, arr->slot_index, 1);
    if (vidx < 0) return;

    uint8_t saved_top = c->reg_top;
    int idx_tmp = 0, val_tmp = 0;
    uint8_t idx_reg = vm_compile_operand(c, node->data.index_access.index, &idx_tmp);
    uint8_t val_reg = vm_compile_operand(c, node->data.index_access.value, &val_tmp);
    if (op == toad_TOKEN_PLUS) {
        vm_emit(c, VM_INS_ABC(VM_OP_VEC_ADD_F, (uint8_t)vidx, idx_reg, val_reg), node);
        if (want_val)
            vm_emit(c, VM_INS_ABC(VM_OP_VEC_GET_F, dst, (uint8_t)vidx, idx_reg), node);
    } else {
        vm_emit(c, VM_INS_ABC(VM_OP_VEC_SET_F, (uint8_t)vidx, idx_reg, val_reg), node);
        if (want_val)
            vm_emit(c, VM_INS_ABC(VM_OP_VEC_GET_F, dst, (uint8_t)vidx, idx_reg), node);
    }
    c->reg_top = saved_top;
}

static void vm_compile_member_set(vm_compiler_t *c, const toad_node_t *node,
                                  int want_val, uint8_t dst) {
    if (c->failed) return;
    if (toad_conditional_update(node->update) || node->optional_chain ||
        !node->data.member_set.member) {
        c->failed = 1;
        return;
    }
    int is_inc = (node->update == TOAD_UPDATE_PREFIX || node->update == TOAD_UPDATE_POSTFIX);
    if (!is_inc && node->update != TOAD_UPDATE_NONE) {
        c->failed = 1;
        return;
    }
    int oidx = 0;
    if (!vm_resolve_obj_receiver(c, node->data.member_set.object, 1, &oidx)) return;
    int fidx = vm_add_field_site(c, (uint8_t)oidx, node->data.member_set.member,
                                 node->data.member_set.object, node, is_inc, 1);
    if (fidx < 0) return;

    uint8_t saved_top = c->reg_top;
    if (is_inc) {
        const toad_node_t *expr = node->data.member_set.value;
        if (!expr || expr->type != TOAD_NODE_BINARY_OP ||
            (expr->data.binary.op != toad_TOKEN_PLUS &&
             expr->data.binary.op != toad_TOKEN_MINUS)) {
            c->failed = 1;
            return;
        }
        int8_t delta = (expr->data.binary.op == toad_TOKEN_PLUS) ? 1 : -1;
        uint8_t old_r = vm_alloc_reg(c);
        vm_emit(c, VM_INS_ABC(VM_OP_GETFIELD_IC, old_r, (uint8_t)fidx, 0), node);
        vm_emit(c, VM_INS_ABC(VM_OP_CHECK_NUM, old_r, 0, 0), node);
        uint8_t new_r = vm_alloc_reg(c);
        vm_emit(c, VM_INS_ABC(VM_OP_ADDI, new_r, old_r, (uint8_t)delta), node);
        vm_emit(c, VM_INS_ABC(VM_OP_SETFIELD_IC, (uint8_t)fidx, new_r, 0), node);
        if (want_val) {
            uint8_t out_r = (node->update == TOAD_UPDATE_POSTFIX) ? old_r : new_r;
            if (dst != out_r)
                vm_emit(c, VM_INS_ABC(VM_OP_MOVE, dst, out_r, 0), NULL);
        }
        c->reg_top = saved_top;
        return;
    }

    int vtmp = 0;
    uint8_t val_reg = vm_compile_operand(c, node->data.member_set.value, &vtmp);
    vm_emit(c, VM_INS_ABC(VM_OP_SETFIELD_IC, (uint8_t)fidx, val_reg, 0), node);
    if (want_val && dst != val_reg)
        vm_emit(c, VM_INS_ABC(VM_OP_MOVE, dst, val_reg, 0), NULL);
    c->reg_top = saved_top;
}

static void vm_compile_binary(vm_compiler_t *c, const toad_node_t *node, uint8_t dst) {
    int op = node->data.binary.op;
    const toad_node_t *lhs = node->data.binary.left;
    const toad_node_t *rhs = node->data.binary.right;

    /* Unary operators */
    if (!lhs) {
        uint8_t saved_top = c->reg_top;
        int rtmp = 0;
        uint8_t rreg = vm_compile_operand(c, rhs, &rtmp);
        if (op == toad_TOKEN_MINUS)
            vm_emit(c, VM_INS_ABC(VM_OP_NEG, dst, rreg, 0), node);
        else if (op == toad_TOKEN_PLUS)
            vm_emit(c, VM_INS_ABC(VM_OP_POS, dst, rreg, 0), node);
        else if (op == toad_TOKEN_NOT)
            vm_emit(c, VM_INS_ABC(VM_OP_NOT, dst, rreg, 0), NULL);
        else
            c->failed = 1;
        c->reg_top = saved_top;
        return;
    }

    /* Short-circuiting operators: &&, ||, ?? */
    if (op == toad_TOKEN_NULLISH) {
        vm_compile_expr(c, lhs, dst);
        int j = vm_emit(c, VM_INS_ASBX(VM_OP_JMPNOTNULL, dst, 0), NULL);
        vm_compile_expr(c, rhs, dst);
        vm_patch_sbx(c, j, (int)c->code_count);
        return;
    }
    if (op == toad_TOKEN_AND || op == toad_TOKEN_OR) {
        vm_compile_expr(c, lhs, dst);
        vm_emit(c, VM_INS_ABC(VM_OP_TOBOOL, dst, dst, 0), NULL);
        int j = vm_emit(c, VM_INS_ASBX(op == toad_TOKEN_AND ? VM_OP_JUMPIFNOT : VM_OP_JUMPIF,
                                       dst, 0), NULL);
        vm_compile_expr(c, rhs, dst);
        vm_emit(c, VM_INS_ABC(VM_OP_TOBOOL, dst, dst, 0), NULL);
        vm_patch_sbx(c, j, (int)c->code_count);
        return;
    }

    /* Keep string concatenation in the AST evaluator. */
    if (op == toad_TOKEN_PLUS &&
        (lhs->type == TOAD_NODE_STRING || rhs->type == TOAD_NODE_STRING)) {
        c->failed = 1;
        return;
    }

    uint8_t saved_top = c->reg_top;

    /* Constant-RHS specialization (eliminates LOADI/LOADK inside tight loops) */
    toad_reg_t rk;
    if (vm_node_scalar_const(rhs, &rk)) {
        if (op == toad_TOKEN_PLUS && rk.tag == TOAD_REG_INT &&
            rk.u.i >= INT8_MIN && rk.u.i <= INT8_MAX) {
            int ltmp = 0;
            uint8_t lreg = vm_compile_operand(c, lhs, &ltmp);
            vm_emit(c, VM_INS_ABC(VM_OP_ADDI, dst, lreg, (uint8_t)(int8_t)rk.u.i), node);
            c->reg_top = saved_top;
            return;
        }
        if (op == toad_TOKEN_MINUS && rk.tag == TOAD_REG_INT &&
            rk.u.i > 0 && rk.u.i <= 128) {
            int ltmp = 0;
            uint8_t lreg = vm_compile_operand(c, lhs, &ltmp);
            vm_emit(c, VM_INS_ABC(VM_OP_ADDI, dst, lreg, (uint8_t)(int8_t)(-rk.u.i)), node);
            c->reg_top = saved_top;
            return;
        }
        if (op == toad_TOKEN_MULTIPLY && rk.tag == TOAD_REG_INT &&
            rk.u.i >= INT8_MIN && rk.u.i <= INT8_MAX) {
            int ltmp = 0;
            uint8_t lreg = vm_compile_operand(c, lhs, &ltmp);
            vm_emit(c, VM_INS_ABC(VM_OP_MULI, dst, lreg, (uint8_t)(int8_t)rk.u.i), node);
            c->reg_top = saved_top;
            return;
        }
        if (op == toad_TOKEN_PLUS || op == toad_TOKEN_MINUS ||
            op == toad_TOKEN_MULTIPLY || op == toad_TOKEN_DIVIDE ||
            op == toad_TOKEN_MOD) {
            int kidx = vm_add_const(c, rk);
            if (kidx >= 0 && kidx < 256) {
                int ltmp = 0;
                uint8_t lreg = vm_compile_operand(c, lhs, &ltmp);
                uint8_t vmop = VM_OP_ADDK;
                if (op == toad_TOKEN_MINUS) vmop = VM_OP_SUBK;
                else if (op == toad_TOKEN_MULTIPLY) vmop = VM_OP_MULK;
                else if (op == toad_TOKEN_DIVIDE) vmop = VM_OP_DIVK;
                else if (op == toad_TOKEN_MOD) vmop = VM_OP_MODK;
                vm_emit(c, VM_INS_ABC(vmop, dst, lreg, (uint8_t)kidx), node);
                c->reg_top = saved_top;
                return;
            }
        }
    }

    int ltmp = 0, rtmp = 0;
    uint8_t lreg = vm_compile_operand(c, lhs, &ltmp);
    uint8_t rreg = vm_compile_operand(c, rhs, &rtmp);

    switch (op) {
        case toad_TOKEN_PLUS:      vm_emit(c, VM_INS_ABC(VM_OP_ADD, dst, lreg, rreg), node); break;
        case toad_TOKEN_MINUS:     vm_emit(c, VM_INS_ABC(VM_OP_SUB, dst, lreg, rreg), node); break;
        case toad_TOKEN_MULTIPLY:  vm_emit(c, VM_INS_ABC(VM_OP_MUL, dst, lreg, rreg), node); break;
        case toad_TOKEN_DIVIDE:    vm_emit(c, VM_INS_ABC(VM_OP_DIV, dst, lreg, rreg), node); break;
        case toad_TOKEN_MOD:       vm_emit(c, VM_INS_ABC(VM_OP_MOD, dst, lreg, rreg), node); break;
        case toad_TOKEN_POWER:     vm_emit(c, VM_INS_ABC(VM_OP_POW, dst, lreg, rreg), node); break;
        case toad_TOKEN_LT:        vm_emit(c, VM_INS_ABC(VM_OP_LT, dst, lreg, rreg), NULL); break;
        case toad_TOKEN_LE:        vm_emit(c, VM_INS_ABC(VM_OP_LE, dst, lreg, rreg), NULL); break;
        case toad_TOKEN_GT:        vm_emit(c, VM_INS_ABC(VM_OP_LT, dst, rreg, lreg), NULL); break;
        case toad_TOKEN_GE:        vm_emit(c, VM_INS_ABC(VM_OP_LE, dst, rreg, lreg), NULL); break;
        case toad_TOKEN_EQ:        vm_emit(c, VM_INS_ABC(VM_OP_EQ, dst, lreg, rreg), NULL); break;
        case toad_TOKEN_NE:        vm_emit(c, VM_INS_ABC(VM_OP_NE, dst, lreg, rreg), NULL); break;
        case toad_TOKEN_STRICT_EQ: vm_emit(c, VM_INS_ABC(VM_OP_STRICT_EQ, dst, lreg, rreg), NULL); break;
        case toad_TOKEN_STRICT_NE: vm_emit(c, VM_INS_ABC(VM_OP_STRICT_NE, dst, lreg, rreg), NULL); break;
        default:
            c->failed = 1;
            break;
    }
    c->reg_top = saved_top;
}

static void vm_compile_expr(vm_compiler_t *c, const toad_node_t *node, uint8_t dst) {
    if (c->failed || !node) { c->failed = 1; return; }
    switch (node->type) {
        case TOAD_NODE_INTEGER:
            vm_emit_load_const(c, dst, vm_reg_int(node->data.integer));
            return;
        case TOAD_NODE_NUMBER:
            if (node->inferred_type == TOAD_VAL_BOOL)
                vm_emit_load_const(c, dst, vm_reg_bool(node->data.number != 0.0));
            else
                vm_emit_load_const(c, dst, vm_reg_num(node->data.number));
            return;
        case TOAD_NODE_NULL:
            vm_emit_load_const(c, dst, vm_reg_null());
            return;
        case TOAD_NODE_STRING: {
            if (c->is_generator || node->data.string.value.len > UINT32_MAX) {
                c->failed = 1;
                return;
            }
            uint32_t slen = (uint32_t)node->data.string.value.len;
            const char *sdata = slen ? node->data.string.value.data : "";
            uint8_t sflags = 1u; /* AST string literals are NUL-terminated */
            if (slen == 0 || memchr(sdata, 0, slen) == NULL) sflags |= 2u;
            vm_emit_load_const(c, dst, vm_reg_str(sdata, slen, sflags));
            return;
        }
        case TOAD_NODE_YIELD: {
            if (!c->is_generator || node->data.yield_expr.delegate || c->send_prim == VM_PRIM_ANY) {
                c->failed = 1;
                return;
            }
            uint8_t saved_top = c->reg_top;
            uint8_t vreg;
            if (node->data.yield_expr.value) {
                int vt = 0;
                vreg = vm_compile_operand(c, node->data.yield_expr.value, &vt);
            } else {
                vreg = vm_alloc_reg(c);
                vm_emit_load_const(c, vreg, vm_reg_null());
            }
            vm_emit(c, VM_INS_ABC(VM_OP_YIELD, dst, vreg, 0), node);
            c->reg_top = saved_top;
            return;
        }
        case TOAD_NODE_VARIABLE: {
            if (toad_ambient_read(node)) { c->failed = 1; return; }
            const char *name = node->data.variable.name;
            int lidx = vm_find_local(c, name);
            uint8_t src;
            if (lidx >= 0) {
                if (c->locals[lidx].is_uninitialized) { c->failed = 1; return; }
                src = c->locals[lidx].reg;
            } else {
                int eidx = vm_get_or_add_ext_var(c, name, node->slot_depth, node->slot_index, 1, 0);
                if (eidx < 0) return;
                if (c->allow_upvals) {
                    vm_emit(c, VM_INS_ABC(VM_OP_GETUPVAL, dst, (uint8_t)eidx, 0), node);
                    return;
                }
                src = c->ext_vars[eidx].reg;
            }
            if (dst != src) vm_emit(c, VM_INS_ABC(VM_OP_MOVE, dst, src, 0), NULL);
            return;
        }
        case TOAD_NODE_BINARY_OP:
            vm_compile_binary(c, node, dst);
            return;
        case TOAD_NODE_ASSIGNMENT:
        case TOAD_NODE_CONSTANT_DECL:
            vm_compile_assignment(c, node, 1, dst);
            return;
        case TOAD_NODE_INDEX: {
            if (node->optional_chain) { c->failed = 1; return; }
            const toad_node_t *arr = node->data.index_access.array;
            if (!arr || arr->type != TOAD_NODE_VARIABLE || toad_ambient_read(arr)) {
                c->failed = 1;
                return;
            }
            int lidx = vm_find_local(c, arr->data.variable.name);
            if (lidx >= 0) {
                if (c->is_generator || c->locals[lidx].is_uninitialized) {
                    c->failed = 1;
                    return;
                }
                uint8_t saved_top = c->reg_top;
                int idx_tmp = 0;
                uint8_t idx_reg = vm_compile_operand(c, node->data.index_access.index, &idx_tmp);
                vm_emit(c, VM_INS_ABC(VM_OP_MAP_INDEX, dst, c->locals[lidx].reg, idx_reg), node);
                c->reg_top = saved_top;
                return;
            }
            int vidx = vm_get_or_add_vec_var(c, arr->data.variable.name,
                                             arr->slot_depth, arr->slot_index, 0);
            if (vidx < 0) return;
            uint8_t saved_top = c->reg_top;
            int idx_tmp = 0;
            uint8_t idx_reg = vm_compile_operand(c, node->data.index_access.index, &idx_tmp);
            vm_emit(c, VM_INS_ABC(VM_OP_VEC_GET_F, dst, (uint8_t)vidx, idx_reg), node);
            c->reg_top = saved_top;
            return;
        }
        case TOAD_NODE_INDEX_SET:
            vm_compile_index_set(c, node, 1, dst);
            return;
        case TOAD_NODE_MEMBER_ACCESS: {
            if (node->optional_chain || node->data.member_access.optional ||
                !node->data.member_access.member) {
                c->failed = 1;
                return;
            }
            const toad_node_t *obj = node->data.member_access.object;
            int is_local_or_expr = 0;
            if (obj && obj->type == TOAD_NODE_VARIABLE && !toad_ambient_read(obj)) {
                if (vm_find_local(c, obj->data.variable.name) >= 0) is_local_or_expr = 1;
            } else if (obj && obj->type != TOAD_NODE_THIS) {
                is_local_or_expr = 1;
            }
            if (is_local_or_expr) {
                if (c->is_generator) { c->failed = 1; return; }
                const char *member = node->data.member_access.member;
                size_t mlen = strlen(member);
                if (mlen > UINT32_MAX) { c->failed = 1; return; }
                int kidx = vm_add_const(c, vm_reg_str(member, (uint32_t)mlen, 3u));
                if (kidx < 0 || kidx >= 256) { c->failed = 1; return; }
                uint8_t saved_top = c->reg_top;
                int obj_tmp = 0;
                uint8_t obj_reg = vm_compile_operand(c, obj, &obj_tmp);
                vm_emit(c, VM_INS_ABC(VM_OP_MAP_GET_K, dst, obj_reg, (uint8_t)kidx), node);
                c->reg_top = saved_top;
                return;
            }
            int oidx = 0;
            if (!vm_resolve_obj_receiver(c, obj, 0, &oidx)) return;
            int fidx = vm_add_field_site(c, (uint8_t)oidx, node->data.member_access.member,
                                         obj, node, 1, 0);
            if (fidx < 0) return;
            vm_emit(c, VM_INS_ABC(VM_OP_GETFIELD_IC, dst, (uint8_t)fidx, 0), node);
            return;
        }
        case TOAD_NODE_MEMBER_SET:
            vm_compile_member_set(c, node, 1, dst);
            return;
        case TOAD_NODE_MEMBER_CALL: {
            if (node->optional_chain || !node->data.member_call.method) {
                c->failed = 1;
                return;
            }
            if (node->annotation &&
                (!node->type_args || toad_ambient_signature(node->annotation) ||
                 toad_is_guard(node->annotation->result))) {
                c->failed = 1;
                return;
            }
            size_t argc = node->data.member_call.arg_count;
            if (argc > TOAD_VM_MAX_PARAMS) { c->failed = 1; return; }
            for (size_t i = 0; i < argc; ++i) {
                if (node->data.member_call.args[i] &&
                    node->data.member_call.args[i]->type == TOAD_NODE_SPREAD) {
                    c->failed = 1;
                    return;
                }
            }
            int oidx = 0;
            if (!vm_resolve_obj_receiver(c, node->data.member_call.object, 0, &oidx)) return;
            int cidx = vm_add_call_site(c, VM_CALL_METHOD, (uint8_t)oidx,
                                        node->data.member_call.method, (uint8_t)argc,
                                        node->data.member_call.object, node);
            if (cidx < 0) return;
            uint8_t saved_top = c->reg_top;
            uint8_t arg_base = c->reg_top;
            for (size_t i = 0; i < argc; ++i) {
                uint8_t areg = vm_alloc_reg(c);
                if (c->failed) return;
                vm_compile_expr(c, node->data.member_call.args[i], areg);
            }
            vm_emit(c, VM_INS_ABC(VM_OP_CALL_VM, dst, (uint8_t)cidx, arg_base), node);
            c->reg_top = saved_top;
            return;
        }
        case TOAD_NODE_SUPER: {
            if (!c->is_method || !node->data.super_expr.is_call ||
                !node->data.super_expr.member || node->optional_chain ||
                node->annotation || node->type_args) {
                c->failed = 1;
                return;
            }
            size_t argc = node->data.super_expr.arg_count;
            if (argc > TOAD_VM_MAX_PARAMS) { c->failed = 1; return; }
            for (size_t i = 0; i < argc; ++i) {
                if (node->data.super_expr.args[i] &&
                    node->data.super_expr.args[i]->type == TOAD_NODE_SPREAD) {
                    c->failed = 1;
                    return;
                }
            }
            int cidx = vm_add_call_site(c, VM_CALL_SUPER, TOAD_VM_OBJ_THIS,
                                        node->data.super_expr.member, (uint8_t)argc,
                                        node, node);
            if (cidx < 0) return;
            uint8_t saved_top = c->reg_top;
            uint8_t arg_base = c->reg_top;
            for (size_t i = 0; i < argc; ++i) {
                uint8_t areg = vm_alloc_reg(c);
                if (c->failed) return;
                vm_compile_expr(c, node->data.super_expr.args[i], areg);
            }
            vm_emit(c, VM_INS_ABC(VM_OP_CALL_VM, dst, (uint8_t)cidx, arg_base), node);
            c->reg_top = saved_top;
            return;
        }
        case TOAD_NODE_FUNCTION_CALL: {
            if (vm_is_await_node(node)) {
                vm_compile_await(c, node, 1, dst);
                return;
            }
            if (node->data.function.callee || node->optional_chain ||
                !node->data.function.name) {
                c->failed = 1;
                return;
            }
            if (node->annotation &&
                (!node->type_args || toad_ambient_signature(node->annotation) ||
                 toad_is_guard(node->annotation->result))) {
                c->failed = 1;
                return;
            }
            size_t argc = node->data.function.arg_count;
            for (size_t i = 0; i < argc; ++i) {
                if (node->data.function.args[i] &&
                    node->data.function.args[i]->type == TOAD_NODE_SPREAD) {
                    c->failed = 1;
                    return;
                }
            }
            int mid = node->type_args ? -1 : vm_lookup_math_id(node->data.function.name, argc);
            if (mid >= 0) {
                c->math_mask |= (1u << (unsigned)mid);
                uint8_t saved_top = c->reg_top;
                if (argc == 1) {
                    int t0 = 0;
                    uint8_t a0 = vm_compile_operand(c, node->data.function.args[0], &t0);
                    vm_emit(c, VM_INS_ABC(VM_OP_MATH1, dst, a0, (uint8_t)mid), node);
                } else {
                    int t0 = 0, t1 = 0;
                    uint8_t a0 = vm_compile_operand(c, node->data.function.args[0], &t0);
                    uint8_t a1 = vm_compile_operand(c, node->data.function.args[1], &t1);
                    uint8_t vmop = (mid == TOAD_FAST_MATH_MIN) ? VM_OP_MATH_MIN : VM_OP_MATH_MAX;
                    vm_emit(c, VM_INS_ABC(vmop, dst, a0, a1), node);
                }
                c->reg_top = saved_top;
                return;
            }
            /* Script-to-script VM call via flat CallInfo stack */
            if (argc > TOAD_VM_MAX_PARAMS || vm_find_local(c, node->data.function.name) >= 0) {
                c->failed = 1;
                return;
            }
            int cidx = vm_add_call_site(c, VM_CALL_FREE, 0, node->data.function.name,
                                        (uint8_t)argc, NULL, node);
            if (cidx < 0) return;
            uint8_t saved_top = c->reg_top;
            uint8_t arg_base = c->reg_top;
            for (size_t i = 0; i < argc; ++i) {
                uint8_t areg = vm_alloc_reg(c);
                if (c->failed) return;
                vm_compile_expr(c, node->data.function.args[i], areg);
            }
            vm_emit(c, VM_INS_ABC(VM_OP_CALL_VM, dst, (uint8_t)cidx, arg_base), node);
            c->reg_top = saved_top;
            return;
        }
        default:
            c->failed = 1;
            return;
    }
}

/* Compile condition and emit a jump-if-FALSE instruction. Returns patch PC and sets
 * *is_short8 = 1 if using an 8-bit signed C offset (else 16-bit sBx). */
static int vm_compile_branch_if_false(vm_compiler_t *c, const toad_node_t *cond,
                                      int *is_short8) {
    *is_short8 = 0;
    if (c->failed || !cond) { c->failed = 1; return -1; }

    if (cond->type == TOAD_NODE_BINARY_OP && cond->data.binary.left) {
        int op = cond->data.binary.op;
        const toad_node_t *lhs = cond->data.binary.left;
        const toad_node_t *rhs = cond->data.binary.right;

        /* Special case: expr == 0 or expr != 0 (e.g. i % 2 == 0, i % 10 == 0) */
        toad_reg_t rk;
        if ((op == toad_TOKEN_EQ || op == toad_TOKEN_NE) &&
            vm_node_scalar_const(rhs, &rk) &&
            ((rk.tag == TOAD_REG_INT && rk.u.i == 0) ||
             (rk.tag == TOAD_REG_NUM && rk.u.n == 0.0))) {
            /* Fused (x % K) == 0 / (x % K) != 0 */
            toad_reg_t mk;
            if (lhs->type == TOAD_NODE_BINARY_OP && lhs->data.binary.left &&
                lhs->data.binary.op == toad_TOKEN_MOD &&
                vm_node_scalar_const(lhs->data.binary.right, &mk)) {
                int kidx = vm_add_const(c, mk);
                if (kidx >= 0 && kidx <= 255) {
                    uint8_t saved_top = c->reg_top;
                    int ltmp = 0;
                    uint8_t lreg = vm_compile_operand(c, lhs->data.binary.left, &ltmp);
                    uint8_t jop = (op == toad_TOKEN_EQ) ? VM_OP_MODK_JNZ : VM_OP_MODK_JZ;
                    int jpc = vm_emit(c, VM_INS_ABC(jop, lreg, (uint8_t)kidx, 0), lhs);
                    c->reg_top = saved_top;
                    *is_short8 = 1;
                    return jpc;
                }
            }
            uint8_t saved_top = c->reg_top;
            int ltmp = 0;
            uint8_t lreg = vm_compile_operand(c, lhs, &ltmp);
            /* If cond is `lhs == 0`, jump when FALSE => jump when lhs != 0 (JNZ_S) */
            uint8_t jop = (op == toad_TOKEN_EQ) ? VM_OP_JNZ_S : VM_OP_JZ_S;
            int jpc = vm_emit(c, VM_INS_ASBX(jop, lreg, 0), NULL);
            c->reg_top = saved_top;
            return jpc;
        }

        /* Constant-RHS relational compare-and-jump: x < K, x <= K, x > K, x >= K */
        if ((op == toad_TOKEN_LT || op == toad_TOKEN_LE ||
             op == toad_TOKEN_GT || op == toad_TOKEN_GE) &&
            vm_node_scalar_const(rhs, &rk)) {
            int kidx = vm_add_const(c, rk);
            if (kidx >= 0 && kidx <= 255) {
                uint8_t saved_top = c->reg_top;
                int ltmp = 0;
                uint8_t lreg = vm_compile_operand(c, lhs, &ltmp);
                uint8_t jop = VM_OP_JGE_K;
                if (op == toad_TOKEN_LE) jop = VM_OP_JGT_K;
                else if (op == toad_TOKEN_GT) jop = VM_OP_JLE_K;
                else if (op == toad_TOKEN_GE) jop = VM_OP_JLT_K;
                int jpc = vm_emit(c, VM_INS_ABC(jop, lreg, (uint8_t)kidx, 0), NULL);
                c->reg_top = saved_top;
                *is_short8 = 1;
                return jpc;
            }
        }

        if (op == toad_TOKEN_LT || op == toad_TOKEN_LE ||
            op == toad_TOKEN_GT || op == toad_TOKEN_GE ||
            op == toad_TOKEN_EQ || op == toad_TOKEN_NE) {
            uint8_t saved_top = c->reg_top;
            int ltmp = 0, rtmp = 0;
            uint8_t lreg = vm_compile_operand(c, lhs, &ltmp);
            uint8_t rreg = vm_compile_operand(c, rhs, &rtmp);
            uint8_t jop = 0;
            uint8_t a = lreg, b = rreg;
            switch (op) {
                case toad_TOKEN_LT: jop = VM_OP_JGE_S; break;
                case toad_TOKEN_LE: jop = VM_OP_JGT_S; break;
                case toad_TOKEN_GT: jop = VM_OP_JGE_S; a = rreg; b = lreg; break;
                case toad_TOKEN_GE: jop = VM_OP_JGT_S; a = rreg; b = lreg; break;
                case toad_TOKEN_EQ: jop = VM_OP_JNE_S; break;
                case toad_TOKEN_NE: jop = VM_OP_JEQ_S; break;
                default: break;
            }
            int jpc = vm_emit(c, VM_INS_ABC(jop, a, b, 0), NULL);
            c->reg_top = saved_top;
            *is_short8 = 1;
            return jpc;
        }
    }

    uint8_t saved_top = c->reg_top;
    int t = 0;
    uint8_t creg = vm_compile_operand(c, cond, &t);
    int jpc = vm_emit(c, VM_INS_ASBX(VM_OP_JUMPIFNOT, creg, 0), NULL);
    c->reg_top = saved_top;
    return jpc;
}

static void vm_patch_branch(vm_compiler_t *c, int pc, int is_short8, int target_pc) {
    if (c->failed || pc < 0) return;
    if (!is_short8) {
        vm_patch_sbx(c, pc, target_pc);
        return;
    }
    int offset = target_pc - (pc + 1);
    if (offset < INT8_MIN || offset > INT8_MAX) {
        /* Fallback: reject chunk if short branch overflows 8-bit range */
        c->failed = 1;
        return;
    }
    uint32_t ins = c->code[pc];
    c->code[pc] = (ins & 0x00FFFFFFu) | ((uint32_t)(uint8_t)(int8_t)offset << 24);
}

/* Pre-scan lexical declarations in a block for TDZ tracking. */
static void vm_prescan_block_lexicals(vm_compiler_t *c, const toad_node_t *block) {
    if (!block || block->type != TOAD_NODE_BLOCK) return;
    for (size_t i = 0; i < block->data.block.count && !c->failed; ++i) {
        const toad_node_t *st = block->data.block.statements[i];
        if (!st) continue;
        if (st->type == TOAD_NODE_ASSIGNMENT || st->type == TOAD_NODE_CONSTANT_DECL) {
            int decl = st->data.assignment.declaration;
            if (decl == toad_TOKEN_VAR) { c->failed = 1; return; }
            if (decl == toad_TOKEN_LET || decl == toad_TOKEN_CONST ||
                st->type == TOAD_NODE_CONSTANT_DECL) {
                vm_reserve_local(c, st->data.assignment.name,
                                 st->type == TOAD_NODE_CONSTANT_DECL || decl == toad_TOKEN_CONST,
                                 st->annotation);
            }
        } else if (st->type == TOAD_NODE_DESTRUCTURING_ASSIGNMENT) {
            c->failed = 1;
            return;
        }
    }
}

static int vm_try_match_for_i(const toad_node_t *node, const char **out_var,
                              int64_t *out_step, uint8_t *out_op,
                              const toad_node_t **out_limit_node) {
    const toad_node_t *init = node->data.for_loop.init;
    const toad_node_t *cond = node->data.for_loop.condition;
    const toad_node_t *post = node->data.for_loop.post;
    const toad_node_t *body = node->data.for_loop.body;
    if (!init || !cond || !post || !body) return 0;

    /* Must initialize a single integer variable */
    if (init->type == TOAD_NODE_BLOCK) {
        if (init->data.block.count != 1) return 0;
        init = init->data.block.statements[0];
        if (!init) return 0;
    }
    if (init->type != TOAD_NODE_ASSIGNMENT || init->data.assignment.declaration == toad_TOKEN_VAR ||
        !init->data.assignment.name || !init->data.assignment.value ||
        init->data.assignment.value->type != TOAD_NODE_INTEGER)
        return 0;
    const char *vname = init->data.assignment.name;

    /* Condition: var (< | <= | > | >=) int_literal */
    if (cond->type != TOAD_NODE_BINARY_OP || !cond->data.binary.left || !cond->data.binary.right)
        return 0;
    const toad_node_t *cl = cond->data.binary.left;
    const toad_node_t *cr = cond->data.binary.right;
    if (cl->type != TOAD_NODE_VARIABLE || toad_ambient_read(cl) ||
        strcmp(cl->data.variable.name, vname) != 0)
        return 0;
    if (cr->type != TOAD_NODE_INTEGER)
        return 0;
    int cop = cond->data.binary.op;
    uint8_t cmp_op;
    int expect_pos_step;
    if (cop == toad_TOKEN_LT)      { cmp_op = 0; expect_pos_step = 1; }
    else if (cop == toad_TOKEN_LE) { cmp_op = 1; expect_pos_step = 1; }
    else if (cop == toad_TOKEN_GT) { cmp_op = 2; expect_pos_step = 0; }
    else if (cop == toad_TOKEN_GE) { cmp_op = 3; expect_pos_step = 0; }
    else return 0;

    /* Post: var = var + K  (or var += K / var++ / var-- / var -= K) */
    if (post->type == TOAD_NODE_BLOCK) {
        if (post->data.block.count != 1) return 0;
        post = post->data.block.statements[0];
        if (!post) return 0;
    }
    if (post->type != TOAD_NODE_ASSIGNMENT || post->data.assignment.declaration ||
        !post->data.assignment.name || strcmp(post->data.assignment.name, vname) != 0 ||
        toad_conditional_update(post->update))
        return 0;
    const toad_node_t *pv = post->data.assignment.value;
    if (!pv || pv->type != TOAD_NODE_BINARY_OP || !pv->data.binary.left || !pv->data.binary.right)
        return 0;
    if (pv->data.binary.left->type != TOAD_NODE_VARIABLE ||
        toad_ambient_read(pv->data.binary.left) ||
        strcmp(pv->data.binary.left->data.variable.name, vname) != 0 ||
        pv->data.binary.right->type != TOAD_NODE_INTEGER)
        return 0;
    int64_t step = pv->data.binary.right->data.integer;
    if (pv->data.binary.op == toad_TOKEN_MINUS) {
        if (step == INT64_MIN) return 0;
        step = -step;
    } else if (pv->data.binary.op != toad_TOKEN_PLUS) {
        return 0;
    }
    if (expect_pos_step ? (step <= 0 || step > INT32_MAX) : (step >= 0 || step < INT32_MIN))
        return 0;

    /* Induction variable must not be mutated inside body */
    if (vm_var_modified_in(body, vname)) return 0;

    *out_var = vname;
    *out_step = step;
    *out_op = cmp_op;
    *out_limit_node = cr;
    return 1;
}

static void vm_compile_for(vm_compiler_t *c, const toad_node_t *node,
                           int want_val, uint8_t dst) {
    if (c->failed) return;
    if (c->loop_depth >= VM_MAX_LOOPS) { c->failed = 1; return; }

    int saved_locals = c->local_count;
    uint8_t saved_top = c->reg_top;
    const toad_node_t *init = node->data.for_loop.init;
    int lexical = eval_for_lexical(init);
    if (lexical) {
        c->scope_depth++;
        if (init->type == TOAD_NODE_BLOCK) {
            vm_prescan_block_lexicals(c, init);
        } else if (init->type == TOAD_NODE_ASSIGNMENT || init->type == TOAD_NODE_CONSTANT_DECL) {
            vm_reserve_local(c, init->data.assignment.name,
                             init->type == TOAD_NODE_CONSTANT_DECL ||
                             init->data.assignment.declaration == toad_TOKEN_CONST,
                             init->annotation);
        } else {
            c->failed = 1;
            return;
        }
    }

    if (want_val)
        vm_emit_load_const(c, dst, vm_reg_num(0.0));

    /* Fast path: canonical integer counting for-loop -> FORPREP_I / FORLOOP_I */
    const char *ind_var = NULL;
    int64_t ind_step = 0;
    uint8_t cmp_op = 0;
    const toad_node_t *limit_node = NULL;
    if (c->for_meta_count < TOAD_VM_MAX_FOR_META &&
        (!c->allow_upvals || lexical) &&
        vm_try_match_for_i(node, &ind_var, &ind_step, &cmp_op, &limit_node)) {
        /* Compile init statement */
        vm_compile_stmt(c, init, 0, 0);
        if (c->failed) return;

        /* Resolve induction variable register */
        uint8_t var_reg = 0;
        int lidx = vm_find_local(c, ind_var);
        if (lidx >= 0) {
            var_reg = c->locals[lidx].reg;
        } else {
            int eidx = vm_find_ext_var(c, ind_var);
            if (eidx < 0) { c->failed = 1; return; }
            c->ext_vars[eidx].is_read = 1;
            c->ext_vars[eidx].is_written = 1;
            var_reg = c->ext_vars[eidx].reg;
        }

        /* Allocate constant limit register alive across the loop */
        uint8_t limit_reg = vm_alloc_reg(c);
        vm_emit_load_const(c, limit_reg, vm_reg_int(limit_node->data.integer));

        uint32_t tick_nodes = vm_count_ast_nodes(node->data.for_loop.condition) +
                              vm_count_ast_nodes(node->data.for_loop.post) +
                              vm_count_ast_nodes(node->data.for_loop.body);
        if (tick_nodes == 0) tick_nodes = 1;
        if (tick_nodes > UINT16_MAX) tick_nodes = UINT16_MAX;

        uint8_t midx = c->for_meta_count++;
        c->for_meta[midx].step = (int32_t)ind_step;
        c->for_meta[midx].tick_nodes = (uint16_t)tick_nodes;
        c->for_meta[midx].var_reg = var_reg;
        c->for_meta[midx].limit_reg = limit_reg;
        c->for_meta[midx].op = cmp_op;
        memset(c->for_meta[midx].pad, 0, sizeof(c->for_meta[midx].pad));

        int prep_pc = vm_emit(c, VM_INS_ASBX(VM_OP_FORPREP_I, midx, 0), node);
        int body_pc = (int)c->code_count;

        vm_loop_ctx_t *lctx = &c->loops[c->loop_depth++];
        lctx->break_count = 0;
        lctx->continue_count = 0;
        lctx->continue_target = -1;
        lctx->try_idx = c->cur_try_idx;

        /* Optimization: if the loop body is a single simple assignment to an
         * outer scalar (e.g. `sum += expr;`) different from ind_var, hoist the
         * copy into `dst` out of the loop body so the hot loop avoids a MOVE
         * on every iteration! */
        const toad_node_t *single = node->data.for_loop.body;
        if (single && single->type == TOAD_NODE_BLOCK &&
            !single->data.block.has_var &&
            !single->data.block.has_lexical_declarations &&
            !single->data.block.has_named_functions &&
            single->data.block.count == 1)
            single = single->data.block.statements[0];

        int hoisted_ext = -1;
        if (want_val && single && single->type == TOAD_NODE_ASSIGNMENT &&
            !single->data.assignment.declaration &&
            single->update != TOAD_UPDATE_POSTFIX &&
            single->data.assignment.name &&
            strcmp(single->data.assignment.name, ind_var) != 0 &&
            vm_find_local(c, single->data.assignment.name) < 0) {
            vm_compile_stmt(c, single, 0, 0);
            hoisted_ext = vm_find_ext_var(c, single->data.assignment.name);
        } else {
            vm_compile_stmt(c, node->data.for_loop.body, want_val, dst);
        }

        int post_pc = (int)c->code_count;
        for (int i = 0; i < lctx->continue_count; ++i)
            vm_patch_sbx(c, lctx->continue_patches[i], post_pc);

        int loop_pc = vm_emit(c, VM_INS_ASBX(VM_OP_FORLOOP_I, midx, 0), node->data.for_loop.post);
        vm_patch_sbx(c, loop_pc, body_pc);

        if (hoisted_ext >= 0 && dst != c->ext_vars[hoisted_ext].reg)
            vm_emit(c, VM_INS_ABC(VM_OP_MOVE, dst, c->ext_vars[hoisted_ext].reg, 0), NULL);

        int exit_pc = (int)c->code_count;
        vm_patch_sbx(c, prep_pc, exit_pc);
        for (int i = 0; i < lctx->break_count; ++i)
            vm_patch_sbx(c, lctx->break_patches[i], exit_pc);

        c->loop_depth--;
        if (lexical) c->scope_depth--;
        c->local_count = saved_locals;
        c->reg_top = saved_top;
        return;
    }

    /* General for loop */
    if (init) vm_compile_stmt(c, init, 0, 0);

    uint32_t tick_nodes = vm_count_ast_nodes(node->data.for_loop.condition) +
                          vm_count_ast_nodes(node->data.for_loop.post) +
                          vm_count_ast_nodes(node->data.for_loop.body);
    if (tick_nodes == 0) tick_nodes = 1;
    if (tick_nodes > UINT16_MAX) tick_nodes = UINT16_MAX;

    int invert = (tick_nodes <= 255u) &&
                 (!node->data.for_loop.condition ||
                  vm_count_ast_nodes(node->data.for_loop.condition) <= 8u);

    int cond_pc = (int)c->code_count;
    int exit_patch = -1;
    int exit_short8 = 0;
    if (node->data.for_loop.condition)
        exit_patch = vm_compile_branch_if_false(c, node->data.for_loop.condition, &exit_short8);

    vm_emit(c, VM_INS_ABX(VM_OP_LOOP_TICK, 0, (uint16_t)tick_nodes), node);
    int body_pc = (int)c->code_count;

    vm_loop_ctx_t *lctx = &c->loops[c->loop_depth++];
    lctx->break_count = 0;
    lctx->continue_count = 0;
    lctx->continue_target = -1;
    lctx->try_idx = c->cur_try_idx;

    vm_compile_stmt(c, node->data.for_loop.body, want_val, dst);

    int post_pc = (int)c->code_count;
    for (int i = 0; i < lctx->continue_count; ++i)
        vm_patch_sbx(c, lctx->continue_patches[i], post_pc);

    if (node->data.for_loop.post)
        vm_compile_stmt(c, node->data.for_loop.post, 0, 0);

    int exit_patch2 = -1;
    int exit_short8_2 = 0;
    if (invert) {
        if (node->data.for_loop.condition)
            exit_patch2 = vm_compile_branch_if_false(c, node->data.for_loop.condition, &exit_short8_2);
        int back_pc = vm_emit(c, VM_INS_ASBX(VM_OP_LOOP_JMP, (uint8_t)tick_nodes, 0), node);
        vm_patch_sbx(c, back_pc, body_pc);
    } else {
        int back_pc = vm_emit(c, VM_INS_ASBX(VM_OP_JMP, 0, 0), NULL);
        vm_patch_sbx(c, back_pc, cond_pc);
    }

    int exit_pc = (int)c->code_count;
    if (exit_patch >= 0) vm_patch_branch(c, exit_patch, exit_short8, exit_pc);
    if (exit_patch2 >= 0) vm_patch_branch(c, exit_patch2, exit_short8_2, exit_pc);
    for (int i = 0; i < lctx->break_count; ++i)
        vm_patch_sbx(c, lctx->break_patches[i], exit_pc);

    c->loop_depth--;
    if (lexical) c->scope_depth--;
    c->local_count = saved_locals;
    c->reg_top = saved_top;
}

static void vm_compile_while(vm_compiler_t *c, const toad_node_t *node,
                             int want_val, uint8_t dst) {
    if (c->failed) return;
    if (c->loop_depth >= VM_MAX_LOOPS) { c->failed = 1; return; }

    if (want_val)
        vm_emit_load_const(c, dst, vm_reg_num(0.0));

    uint32_t tick_nodes = vm_count_ast_nodes(node->data.while_loop.condition) +
                          vm_count_ast_nodes(node->data.while_loop.body);
    if (tick_nodes == 0) tick_nodes = 1;
    if (tick_nodes > UINT16_MAX) tick_nodes = UINT16_MAX;

    int invert = (tick_nodes <= 255u) &&
                 vm_count_ast_nodes(node->data.while_loop.condition) <= 8u;

    int cond_pc = (int)c->code_count;
    int exit_short8 = 0;
    int exit_patch = vm_compile_branch_if_false(c, node->data.while_loop.condition, &exit_short8);

    vm_emit(c, VM_INS_ABX(VM_OP_LOOP_TICK, 0, (uint16_t)tick_nodes), node);
    int body_pc = (int)c->code_count;

    vm_loop_ctx_t *lctx = &c->loops[c->loop_depth++];
    lctx->break_count = 0;
    lctx->continue_count = 0;
    lctx->continue_target = invert ? -1 : cond_pc;
    lctx->try_idx = c->cur_try_idx;

    vm_compile_stmt(c, node->data.while_loop.body, want_val, dst);

    int exit_patch2 = -1;
    int exit_short8_2 = 0;
    if (invert) {
        int tail_cond_pc = (int)c->code_count;
        for (int i = 0; i < lctx->continue_count; ++i)
            vm_patch_sbx(c, lctx->continue_patches[i], tail_cond_pc);
        exit_patch2 = vm_compile_branch_if_false(c, node->data.while_loop.condition, &exit_short8_2);
        int back_pc = vm_emit(c, VM_INS_ASBX(VM_OP_LOOP_JMP, (uint8_t)tick_nodes, 0), node);
        vm_patch_sbx(c, back_pc, body_pc);
    } else {
        int back_pc = vm_emit(c, VM_INS_ASBX(VM_OP_JMP, 0, 0), NULL);
        vm_patch_sbx(c, back_pc, cond_pc);
    }

    int exit_pc = (int)c->code_count;
    vm_patch_branch(c, exit_patch, exit_short8, exit_pc);
    if (exit_patch2 >= 0) vm_patch_branch(c, exit_patch2, exit_short8_2, exit_pc);
    for (int i = 0; i < lctx->break_count; ++i)
        vm_patch_sbx(c, lctx->break_patches[i], exit_pc);

    c->loop_depth--;
}

static void vm_compile_await(vm_compiler_t *c, const toad_node_t *node,
                             int want_val, uint8_t dst) {
    if (c->failed || !c->allow_await || !vm_is_await_node(node)) {
        c->failed = 1;
        return;
    }
    const toad_node_t *arg = node->data.function.args[0];
    if (!arg) { c->failed = 1; return; }

    uint8_t res_prim = VM_PRIM_ANY;
    int has_typed_prim = 0;
    if (node->annotation && node->annotation->result) {
        const toad_type_t *rt = node->annotation->result;
        if (rt->kind == TOAD_TYPE_NAME && !rt->children && !rt->result &&
            rt->name && strcmp(rt->name, "void") == 0) {
            res_prim = VM_PRIM_VOID;
            has_typed_prim = 1;
        } else if (vm_classify_prim_contract(rt, &res_prim) && res_prim != VM_PRIM_ANY) {
            has_typed_prim = 1;
        }
    }

    if (arg->type == TOAD_NODE_MEMBER_CALL) {
        if (arg->optional_chain || !arg->data.member_call.method ||
            !arg->data.member_call.object ||
            arg->data.member_call.object->type != TOAD_NODE_VARIABLE ||
            toad_ambient_read(arg->data.member_call.object) ||
            !arg->data.member_call.object->data.variable.name ||
            vm_find_local(c, arg->data.member_call.object->data.variable.name) >= 0) {
            c->failed = 1;
            return;
        }
        size_t argc = arg->data.member_call.arg_count;
        if (argc > TOAD_VM_MAX_PARAMS) { c->failed = 1; return; }
        for (size_t i = 0; i < argc; ++i) {
            if (arg->data.member_call.args[i] &&
                arg->data.member_call.args[i]->type == TOAD_NODE_SPREAD) {
                c->failed = 1;
                return;
            }
        }
        if (want_val && !has_typed_prim) { c->failed = 1; return; }
        int aidx = vm_add_await_site(c, VM_AWAIT_MEMBER_CALL, arg, node,
                                     (uint8_t)argc, res_prim);
        if (aidx < 0) return;
        uint8_t saved_top = c->reg_top;
        uint8_t arg_base = c->reg_top;
        for (size_t i = 0; i < argc; ++i) {
            uint8_t areg = vm_alloc_reg(c);
            if (c->failed) return;
            vm_compile_expr(c, arg->data.member_call.args[i], areg);
        }
        vm_emit(c, VM_INS_ABC(VM_OP_AWAIT_CALL, want_val ? dst : 255u,
                              (uint8_t)aidx, arg_base), node);
        c->reg_top = saved_top;
        return;
    }

    if (arg->type == TOAD_NODE_FUNCTION_CALL) {
        int is_fast_math = !arg->data.function.callee && !arg->optional_chain &&
                           !arg->type_args &&
                           vm_lookup_math_id(arg->data.function.name,
                                             arg->data.function.arg_count) >= 0;
        if (!is_fast_math) {
            if (vm_is_await_node(arg) || arg->data.function.callee || arg->optional_chain ||
                !arg->data.function.name || vm_find_local(c, arg->data.function.name) >= 0) {
                c->failed = 1;
                return;
            }
            size_t argc = arg->data.function.arg_count;
            if (argc > TOAD_VM_MAX_PARAMS) { c->failed = 1; return; }
            for (size_t i = 0; i < argc; ++i) {
                if (arg->data.function.args[i] &&
                    arg->data.function.args[i]->type == TOAD_NODE_SPREAD) {
                    c->failed = 1;
                    return;
                }
            }
            if (want_val && !has_typed_prim) { c->failed = 1; return; }
            int aidx = vm_add_await_site(c, VM_AWAIT_FREE_CALL, arg, node,
                                         (uint8_t)argc, res_prim);
            if (aidx < 0) return;
            uint8_t saved_top = c->reg_top;
            uint8_t arg_base = c->reg_top;
            for (size_t i = 0; i < argc; ++i) {
                uint8_t areg = vm_alloc_reg(c);
                if (c->failed) return;
                vm_compile_expr(c, arg->data.function.args[i], areg);
            }
            vm_emit(c, VM_INS_ABC(VM_OP_AWAIT_CALL, want_val ? dst : 255u,
                                  (uint8_t)aidx, arg_base), node);
            c->reg_top = saved_top;
            return;
        }
    }

    if (arg->type == TOAD_NODE_VARIABLE && !toad_ambient_read(arg) &&
        arg->data.variable.name && vm_find_local(c, arg->data.variable.name) < 0) {
        if (want_val && !has_typed_prim) { c->failed = 1; return; }
        int aidx = vm_add_await_site(c, VM_AWAIT_VAR, arg, node, 0, res_prim);
        if (aidx < 0) return;
        vm_emit(c, VM_INS_ABC(VM_OP_AWAIT_CALL, want_val ? dst : 255u,
                              (uint8_t)aidx, 0), node);
        return;
    }

    /* Pure scalar expression: guaranteed non-awaitable, resolves synchronously. */
    uint8_t saved_top = c->reg_top;
    uint8_t target = want_val ? dst : vm_alloc_reg(c);
    vm_compile_expr(c, arg, target);
    c->reg_top = saved_top;
}

static void vm_compile_try_catch(vm_compiler_t *c, const toad_node_t *node, int want_val) {
    if (c->failed || !c->allow_try || want_val || !node->data.try_catch.try_body) {
        c->failed = 1;
        return;
    }
    if (c->try_count >= TOAD_VM_MAX_TRY_HANDLERS) {
        c->failed = 1;
        return;
    }
    const toad_node_t *catch_body = node->data.try_catch.catch_body;
    const toad_node_t *finally_body = node->data.try_catch.finally_body;
    if (catch_body && node->data.try_catch.catch_var &&
        vm_var_referenced_in(catch_body, node->data.try_catch.catch_var)) {
        c->failed = 1;
        return;
    }

    uint8_t hidx = c->try_count++;
    uint16_t parent_idx = c->cur_try_idx;
    toad_vm_try_handler_t *h = &c->try_handlers[hidx];
    h->try_start = (uint16_t)c->code_count;
    h->try_end = h->try_start;
    h->catch_pc = UINT16_MAX;
    h->catch_end = UINT16_MAX;
    h->finally_pc = UINT16_MAX;
    h->finally_end = UINT16_MAX;
    h->parent_idx = parent_idx;
    h->pad = 0;

    c->cur_try_idx = hidx;
    vm_compile_stmt(c, node->data.try_catch.try_body, 0, 0);
    int skip_catch_jmp = -1;
    if (catch_body)
        skip_catch_jmp = vm_emit(c, VM_INS_ASBX(VM_OP_JMP, 0, 0), NULL);
    c->try_handlers[hidx].try_end = (uint16_t)c->code_count;

    if (catch_body) {
        c->try_handlers[hidx].catch_pc = (uint16_t)c->code_count;
        vm_compile_stmt(c, catch_body, 0, 0);
        c->try_handlers[hidx].catch_end = (uint16_t)c->code_count;
        vm_patch_sbx(c, skip_catch_jmp, (int)c->code_count);
    }

    if (finally_body) {
        c->try_handlers[hidx].finally_pc = (uint16_t)c->code_count;
        vm_compile_stmt(c, finally_body, 0, 0);
        vm_emit(c, VM_INS_ABC(VM_OP_END_FINALLY, hidx, 0, 0), node);
        c->try_handlers[hidx].finally_end = (uint16_t)c->code_count;
    }
    c->cur_try_idx = parent_idx;
}

static void vm_compile_stmt(vm_compiler_t *c, const toad_node_t *node,
                            int want_val, uint8_t dst) {
    if (c->failed) return;
    if (!node) {
        if (want_val) vm_emit_load_const(c, dst, vm_reg_num(0.0));
        return;
    }

    switch (node->type) {
        case TOAD_NODE_BLOCK: {
            if (node->data.block.has_var || node->data.block.has_named_functions ||
                node->data.block.is_generator || node->data.block.is_async_body) {
                c->failed = 1;
                return;
            }
            int saved_locals = c->local_count;
            uint8_t saved_top = c->reg_top;
            int pushed = node->data.block.has_lexical_declarations;
            if (pushed) {
                c->scope_depth++;
                vm_prescan_block_lexicals(c, node);
            }
            if (node->data.block.count == 0) {
                if (want_val) vm_emit_load_const(c, dst, vm_reg_num(0.0));
            } else {
                for (size_t i = 0; i < node->data.block.count && !c->failed; ++i) {
                    int is_last = (i + 1 == node->data.block.count);
                    vm_compile_stmt(c, node->data.block.statements[i],
                                    want_val && is_last, dst);
                }
            }
            if (pushed) c->scope_depth--;
            c->local_count = saved_locals;
            c->reg_top = saved_top;
            return;
        }
        case TOAD_NODE_IF: {
            int else_short8 = 0;
            int else_patch = vm_compile_branch_if_false(c, node->data.if_stmt.condition,
                                                        &else_short8);
            vm_compile_stmt(c, node->data.if_stmt.if_branch, want_val, dst);
            if (node->data.if_stmt.else_branch) {
                int end_patch = vm_emit(c, VM_INS_ASBX(VM_OP_JMP, 0, 0), NULL);
                vm_patch_branch(c, else_patch, else_short8, (int)c->code_count);
                vm_compile_stmt(c, node->data.if_stmt.else_branch, want_val, dst);
                vm_patch_sbx(c, end_patch, (int)c->code_count);
            } else {
                if (want_val) {
                    int end_patch = vm_emit(c, VM_INS_ASBX(VM_OP_JMP, 0, 0), NULL);
                    vm_patch_branch(c, else_patch, else_short8, (int)c->code_count);
                    vm_emit_load_const(c, dst, vm_reg_num(0.0));
                    vm_patch_sbx(c, end_patch, (int)c->code_count);
                } else {
                    vm_patch_branch(c, else_patch, else_short8, (int)c->code_count);
                }
            }
            return;
        }
        case TOAD_NODE_FOR:
            vm_compile_for(c, node, want_val, dst);
            return;
        case TOAD_NODE_WHILE:
            vm_compile_while(c, node, want_val, dst);
            return;
        case TOAD_NODE_ASSIGNMENT:
        case TOAD_NODE_CONSTANT_DECL:
            vm_compile_assignment(c, node, want_val, dst);
            return;
        case TOAD_NODE_INDEX_SET:
            vm_compile_index_set(c, node, want_val, dst);
            return;
        case TOAD_NODE_MEMBER_SET:
            vm_compile_member_set(c, node, want_val, dst);
            return;
        case TOAD_NODE_TRY_CATCH:
            vm_compile_try_catch(c, node, want_val);
            return;
        case TOAD_NODE_THROW: {
            if (!c->allow_try) { c->failed = 1; return; }
            const toad_node_t *val = node->data.throw_stmt.value;
            if (val && val->type == TOAD_NODE_STRING) {
                vm_emit(c, VM_INS_ABC(VM_OP_THROW, 0, 1, 0), node);
                return;
            }
            uint8_t saved_top = c->reg_top;
            uint8_t vreg;
            if (val) {
                int vt = 0;
                vreg = vm_compile_operand(c, val, &vt);
            } else {
                vreg = vm_alloc_reg(c);
                vm_emit_load_const(c, vreg, vm_reg_num(0.0));
            }
            vm_emit(c, VM_INS_ABC(VM_OP_THROW, vreg, 0, 0), node);
            c->reg_top = saved_top;
            return;
        }
        case TOAD_NODE_YIELD: {
            if (!c->is_generator || node->data.yield_expr.delegate) {
                c->failed = 1;
                return;
            }
            if (want_val && c->send_prim == VM_PRIM_ANY) {
                c->failed = 1;
                return;
            }
            uint8_t saved_top = c->reg_top;
            uint8_t vreg;
            if (node->data.yield_expr.value) {
                int vt = 0;
                vreg = vm_compile_operand(c, node->data.yield_expr.value, &vt);
            } else {
                vreg = vm_alloc_reg(c);
                vm_emit_load_const(c, vreg, vm_reg_null());
            }
            vm_emit(c, VM_INS_ABC(VM_OP_YIELD, want_val ? dst : 255u, vreg, 0), node);
            c->reg_top = saved_top;
            return;
        }
        case TOAD_NODE_FLOW: {
            int ftype = node->data.flow.type;
            if (ftype == toad_TOKEN_RETURN) {
                uint8_t saved_top = c->reg_top;
                uint8_t rreg;
                if (node->data.flow.value) {
                    int rt = 0;
                    rreg = vm_compile_operand(c, node->data.flow.value, &rt);
                } else {
                    rreg = vm_alloc_reg(c);
                    vm_emit_load_const(c, rreg, c->is_generator ? vm_reg_null() : vm_reg_num(0.0));
                }
                vm_emit(c, VM_INS_ABC(VM_OP_RETURN, rreg, 0, 0), node);
                c->reg_top = saved_top;
                return;
            }
            if (ftype == toad_TOKEN_BREAK || ftype == toad_TOKEN_CONTINUE) {
                int64_t dist = 0;
                if (node->data.flow.value) {
                    if (node->data.flow.value->type != TOAD_NODE_INTEGER ||
                        node->data.flow.value->data.integer < 0) {
                        c->failed = 1;
                        return;
                    }
                    dist = node->data.flow.value->data.integer;
                }
                if (dist >= c->loop_depth) {
                    c->failed = 1;
                    return;
                }
                vm_loop_ctx_t *target = &c->loops[c->loop_depth - 1 - (int)dist];
                uint8_t jop = (c->cur_try_idx != target->try_idx) ? VM_OP_UNWIND_JMP : VM_OP_JMP;
                int jpc = vm_emit(c, VM_INS_ASBX(jop, 0, 0), NULL);
                if (ftype == toad_TOKEN_BREAK) {
                    if (target->break_count >= VM_MAX_PATCHES) { c->failed = 1; return; }
                    target->break_patches[target->break_count++] = jpc;
                } else {
                    if (target->continue_target >= 0) {
                        vm_patch_sbx(c, jpc, target->continue_target);
                    } else {
                        if (target->continue_count >= VM_MAX_PATCHES) { c->failed = 1; return; }
                        target->continue_patches[target->continue_count++] = jpc;
                    }
                }
                return;
            }
            c->failed = 1;
            return;
        }
        case TOAD_NODE_TYPE_ALIAS:
            if (want_val) vm_emit_load_const(c, dst, vm_reg_num(0.0));
            return;
        case TOAD_NODE_FUNCTION_CALL:
            if (vm_is_await_node(node)) {
                vm_compile_await(c, node, want_val, want_val ? dst : 255u);
                return;
            }
            /* fallthrough */
        default: {
            uint8_t saved_top = c->reg_top;
            uint8_t target = want_val ? dst : vm_alloc_reg(c);
            vm_compile_expr(c, node, target);
            c->reg_top = saved_top;
            return;
        }
    }
}

static inline void vm_compiler_init(vm_compiler_t *c, mem_pool_t *arena,
                                    uint8_t is_func, uint8_t is_method,
                                    uint8_t allow_upvals,
                                    const char *func_name) {
    c->arena = arena;
    c->failed = 0;
    c->code_count = 0;
    c->const_count = 0;
    c->ext_count = 0;
    c->vec_count = 0;
    c->obj_count = 0;
    c->field_count = 0;
    c->for_meta_count = 0;
    c->site_count = 0;
    c->call_count = 0;
    c->await_count = 0;
    c->try_count = 0;
    c->cur_try_idx = UINT16_MAX;
    c->is_func = is_func;
    c->is_method = is_method;
    c->is_generator = 0;
    c->is_async_fn = 0;
    c->allow_await = 0;
    c->allow_try = 0;
    c->send_prim = VM_PRIM_ANY;
    c->allow_upvals = allow_upvals;
    c->func_name = func_name;
    c->local_count = 0;
    c->scope_depth = 0;
    c->loop_depth = 0;
    c->math_mask = 0;
    c->reg_top = 0;
    c->max_regs = 0;
    c->last_reg = 0;
}

static void vm_compile_for_of(vm_compiler_t *c, const toad_node_t *node,
                              int want_val, uint8_t dst) {
    if (c->failed || !node || node->type != TOAD_NODE_FOR_IN || c->loop_depth != 0) {
        c->failed = 1;
        return;
    }
    int decl = node->data.for_in.declaration;
    if (node->data.for_in.of_values != 1 ||
        !node->data.for_in.var_name || !*node->data.for_in.var_name ||
        (decl != toad_TOKEN_LET && decl != toad_TOKEN_CONST) ||
        node->annotation != NULL) {
        c->failed = 1;
        return;
    }

    int saved_locals = c->local_count;
    uint8_t saved_top = c->reg_top;
    c->scope_depth++;
    int lidx = vm_reserve_local(c, node->data.for_in.var_name, decl == toad_TOKEN_CONST, NULL);
    if (lidx < 0 || c->failed) return;
    c->locals[lidx].is_uninitialized = 0;
    uint8_t var_reg = c->locals[lidx].reg;

    if (want_val)
        vm_emit_load_const(c, dst, vm_reg_num(0.0));

    int loop_pc = (int)c->code_count;
    int next_pc = vm_emit(c, VM_INS_ASBX(VM_OP_FOR_OF_NEXT, var_reg, 0), node);

    vm_loop_ctx_t *lctx = &c->loops[c->loop_depth++];
    lctx->break_count = 0;
    lctx->continue_count = 0;
    lctx->continue_target = loop_pc;
    lctx->try_idx = c->cur_try_idx;

    vm_compile_stmt(c, node->data.for_in.body, want_val, dst);

    int back_pc = vm_emit(c, VM_INS_ASBX(VM_OP_JMP, 0, 0), NULL);
    vm_patch_sbx(c, back_pc, loop_pc);

    int exit_pc = (int)c->code_count;
    vm_patch_sbx(c, next_pc, exit_pc);
    for (int i = 0; i < lctx->break_count; ++i)
        vm_patch_sbx(c, lctx->break_patches[i], exit_pc);

    c->loop_depth--;
    c->scope_depth--;
    c->local_count = saved_locals;
    c->reg_top = saved_top;
}

static toad_bc_chunk_t *vm_compile_loop(toad_node_t *loop_node) {
    if (!loop_node || !loop_node->arena) return NULL;
    if (loop_node->type != TOAD_NODE_FOR && loop_node->type != TOAD_NODE_WHILE &&
        loop_node->type != TOAD_NODE_FOR_IN)
        return NULL;

    vm_compiler_t c;
    vm_compiler_init(&c, loop_node->arena, 0, 0, 0, NULL);
    c.last_reg = 0; /* R[0] holds loop completion value */
    /* R[1..TOAD_VM_MAX_EXT_VARS] are reserved exclusively for promoted outer
     * variables so expression temp save/restore can never alias them. */
    c.reg_top = (uint8_t)(1 + TOAD_VM_MAX_EXT_VARS);
    c.max_regs = c.reg_top;

    if (loop_node->type == TOAD_NODE_FOR)
        vm_compile_for(&c, loop_node, 1, c.last_reg);
    else if (loop_node->type == TOAD_NODE_WHILE)
        vm_compile_while(&c, loop_node, 1, c.last_reg);
    else
        vm_compile_for_of(&c, loop_node, 1, c.last_reg);

    vm_emit(&c, VM_INS_ABC(VM_OP_HALT, c.last_reg, 0, 0), NULL);
    if (c.failed || c.code_count == 0) return NULL;

    /* Reject if any promoted outer/vec/obj variable name collides with a fast-math builtin */
    if (c.math_mask != 0) {
        for (int mid = 0; mid < TOAD_FAST_MATH_COUNT; ++mid) {
            if (!(c.math_mask & (1u << (unsigned)mid))) continue;
            const char *mname = toad_math_fast_name(mid);
            if (!mname) return NULL;
            if (vm_find_ext_var(&c, mname) >= 0 || vm_find_vec_var(&c, mname) >= 0 ||
                vm_find_obj_var(&c, mname) >= 0)
                return NULL;
        }
    }

    /* Reject if any promoted outer/vec/obj variable name collides with a free call target */
    for (uint8_t s = 0; s < c.call_count; ++s) {
        if (c.call_sites[s].kind != VM_CALL_FREE) continue;
        const char *cname = c.call_sites[s].name;
        if (vm_find_ext_var(&c, cname) >= 0 || vm_find_vec_var(&c, cname) >= 0 ||
            vm_find_obj_var(&c, cname) >= 0)
            return NULL;
    }

    /* Allocate immutable chunk inside ast->arena (auto-freed with AST & memory-counted). */
    mem_pool_t *arena = loop_node->arena;
    toad_bc_chunk_t *chunk = (toad_bc_chunk_t *)mem_alloc(arena, sizeof(toad_bc_chunk_t));
    if (!chunk) return NULL;
    memset(chunk, 0, sizeof(*chunk));

    chunk->code = (uint32_t *)mem_alloc(arena, c.code_count * sizeof(uint32_t));
    if (!chunk->code) return NULL;
    memcpy(chunk->code, c.code, c.code_count * sizeof(uint32_t));
    chunk->code_count = c.code_count;

    if (c.const_count > 0) {
        chunk->consts = (toad_reg_t *)mem_alloc(arena, c.const_count * sizeof(toad_reg_t));
        if (!chunk->consts) return NULL;
        memcpy(chunk->consts, c.consts, c.const_count * sizeof(toad_reg_t));
        chunk->const_count = c.const_count;
    }
    if (c.ext_count > 0) {
        chunk->ext_vars = (toad_vm_ext_var_t *)mem_alloc(arena, c.ext_count * sizeof(toad_vm_ext_var_t));
        if (!chunk->ext_vars) return NULL;
        memcpy(chunk->ext_vars, c.ext_vars, c.ext_count * sizeof(toad_vm_ext_var_t));
        chunk->num_ext = c.ext_count;
    }
    if (c.vec_count > 0) {
        chunk->vec_vars = (toad_vm_vec_var_t *)mem_alloc(arena, c.vec_count * sizeof(toad_vm_vec_var_t));
        if (!chunk->vec_vars) return NULL;
        memcpy(chunk->vec_vars, c.vec_vars, c.vec_count * sizeof(toad_vm_vec_var_t));
        chunk->num_vecs = c.vec_count;
    }
    if (c.obj_count > 0) {
        chunk->obj_vars = (toad_vm_obj_var_t *)mem_alloc(arena, c.obj_count * sizeof(toad_vm_obj_var_t));
        if (!chunk->obj_vars) return NULL;
        memcpy(chunk->obj_vars, c.obj_vars, c.obj_count * sizeof(toad_vm_obj_var_t));
        chunk->num_objs = c.obj_count;
    }
    if (c.field_count > 0) {
        chunk->field_sites = (toad_vm_field_site_t *)mem_alloc(arena, c.field_count * sizeof(toad_vm_field_site_t));
        if (!chunk->field_sites) return NULL;
        memcpy(chunk->field_sites, c.field_sites, c.field_count * sizeof(toad_vm_field_site_t));
        chunk->num_fields = c.field_count;
    }
    if (c.for_meta_count > 0) {
        chunk->for_meta = (toad_vm_for_meta_t *)mem_alloc(arena, c.for_meta_count * sizeof(toad_vm_for_meta_t));
        if (!chunk->for_meta) return NULL;
        memcpy(chunk->for_meta, c.for_meta, c.for_meta_count * sizeof(toad_vm_for_meta_t));
        chunk->num_for_meta = c.for_meta_count;
    }
    if (c.site_count > 0) {
        chunk->sites = (toad_vm_site_t *)mem_alloc(arena, c.site_count * sizeof(toad_vm_site_t));
        if (!chunk->sites) return NULL;
        memcpy(chunk->sites, c.sites, c.site_count * sizeof(toad_vm_site_t));
        chunk->site_count = c.site_count;
    }
    if (c.call_count > 0) {
        chunk->call_sites = (toad_vm_call_site_t *)mem_alloc(arena, c.call_count * sizeof(toad_vm_call_site_t));
        if (!chunk->call_sites) return NULL;
        memcpy(chunk->call_sites, c.call_sites, c.call_count * sizeof(toad_vm_call_site_t));
        chunk->num_calls = c.call_count;
    }

    chunk->root_node = loop_node;
    chunk->init_nodes = (loop_node->type == TOAD_NODE_FOR)
                            ? vm_count_ast_nodes(loop_node->data.for_loop.init)
                            : 0u;
    if (loop_node->type == TOAD_NODE_FOR_IN) {
        uint32_t tn = vm_count_ast_nodes(loop_node->data.for_in.body);
        if (tn == 0) tn = 1;
        if (tn > UINT16_MAX) tn = UINT16_MAX;
        chunk->entry_nodes = (uint16_t)tn;
        chunk->is_for_of = 1;
    }
    chunk->math_mask = c.math_mask;
    chunk->num_regs = c.max_regs;
    chunk->last_reg = c.last_reg;
    return chunk;
}

static int vm_compile_callable_core(vm_compiler_t *c, const toad_node_t *body,
                                    const char *name, toad_node_t **params,
                                    size_t argc, int is_method, int allow_upvals,
                                    uint8_t *out_ret_prim,
                                    uint8_t out_param_prims[TOAD_VM_MAX_PARAMS],
                                    const toad_type_t *out_param_contracts[TOAD_VM_MAX_PARAMS],
                                    const toad_node_t *out_param_sites[TOAD_VM_MAX_PARAMS],
                                    uint8_t *out_has_param_contracts,
                                    uint8_t *out_is_generic) {
    if (!body) return 0;
    if (body->type == TOAD_NODE_BLOCK) {
        if (body->data.block.is_generator || body->data.block.is_async_body ||
            body->data.block.has_var || body->data.block.has_named_functions)
            return 0;
    }
    if (toad_is_guard(body->annotation)) return 0;

    uint8_t is_generic = (uint8_t)(body->type_args != NULL);
    uint8_t ret_prim = VM_PRIM_ANY;
    if (body->annotation && body->annotation->kind == TOAD_TYPE_NAME &&
        !body->annotation->children && !body->annotation->result &&
        body->annotation->name && strcmp(body->annotation->name, "void") == 0) {
        ret_prim = VM_PRIM_VOID;
    } else if (!vm_classify_prim_contract(body->annotation, &ret_prim)) {
        if (!allow_upvals && toad_type_needs_bindings(body->annotation)) {
            is_generic = 1;
            ret_prim = VM_PRIM_ANY;
        } else {
            return 0;
        }
    }
    if (argc > TOAD_VM_MAX_PARAMS) return 0;

    vm_compiler_init(c, body->arena, 1, (uint8_t)(is_method != 0),
                     (uint8_t)(allow_upvals != 0), name);

    uint8_t has_param_contracts = 0;
    for (size_t i = 0; i < argc; ++i) {
        toad_node_t *p = params ? params[i] : NULL;
        if (!p || p->type != TOAD_NODE_VARIABLE || !p->data.variable.name ||
            p->optional_parameter)
            return 0;
        uint8_t pprim = VM_PRIM_ANY;
        const toad_type_t *local_ann = p->annotation;
        int lock_param_contract = 0;
        if (!vm_classify_prim_contract(p->annotation, &pprim)) {
            if (!allow_upvals && toad_type_needs_bindings(p->annotation)) {
                is_generic = 1;
                pprim = VM_PRIM_ANY;
                local_ann = NULL;
                lock_param_contract = 1;
            } else if (p->annotation && !toad_type_needs_bindings(p->annotation)) {
                pprim = VM_PRIM_CONTRACT;
                local_ann = NULL;
                lock_param_contract = 1;
            } else {
                return 0;
            }
        }
        int lidx = vm_reserve_local(c, p->data.variable.name, 0, local_ann);
        if (lidx < 0 || c->failed) return 0;
        c->locals[lidx].is_uninitialized = 0;
        if (lock_param_contract) c->locals[lidx].prim_contract = VM_PRIM_CONTRACT;
        out_param_prims[i] = pprim;
        out_param_contracts[i] = p->annotation;
        out_param_sites[i] = p;
        if (pprim != VM_PRIM_ANY) has_param_contracts = 1;
    }
    if (allow_upvals && is_generic) return 0;

    c->last_reg = vm_alloc_reg(c);
    if (c->failed) return 0;

    vm_compile_stmt(c, body, 1, c->last_reg);
    if (c->failed) return 0;
    if (c->code_count == 0 || VM_OP(c->code[c->code_count - 1]) != VM_OP_RETURN)
        vm_emit(c, VM_INS_ABC(VM_OP_RETURN, c->last_reg, 0, 0), body);
    if (c->failed || c->code_count == 0 || c->vec_count > 0 || c->obj_count > 0)
        return 0;
    if (!allow_upvals && c->ext_count > 0) return 0;

    *out_ret_prim = ret_prim;
    *out_has_param_contracts = has_param_contracts;
    *out_is_generic = is_generic;
    return 1;
}

static toad_bc_chunk_t *vm_compile_callable(toad_node_t *body, const char *name,
                                            toad_node_t **params, size_t argc,
                                            int is_method) {
    if (!body || body->type != TOAD_NODE_BLOCK || !body->arena) return NULL;

    vm_compiler_t c;
    uint8_t ret_prim = VM_PRIM_ANY;
    uint8_t param_prims[TOAD_VM_MAX_PARAMS] = {0};
    const toad_type_t *param_contracts[TOAD_VM_MAX_PARAMS] = {0};
    const toad_node_t *param_sites[TOAD_VM_MAX_PARAMS] = {0};
    uint8_t has_param_contracts = 0;
    uint8_t is_generic = 0;
    if (!vm_compile_callable_core(&c, body, name, params, argc, is_method, 0,
                                  &ret_prim, param_prims, param_contracts,
                                  param_sites, &has_param_contracts, &is_generic))
        return NULL;

    mem_pool_t *arena = body->arena;
    toad_bc_chunk_t *chunk = (toad_bc_chunk_t *)mem_alloc(arena, sizeof(toad_bc_chunk_t));
    if (!chunk) return NULL;
    memset(chunk, 0, sizeof(*chunk));

    chunk->code = (uint32_t *)mem_alloc(arena, c.code_count * sizeof(uint32_t));
    if (!chunk->code) return NULL;
    memcpy(chunk->code, c.code, c.code_count * sizeof(uint32_t));
    chunk->code_count = c.code_count;

    if (c.const_count > 0) {
        chunk->consts = (toad_reg_t *)mem_alloc(arena, c.const_count * sizeof(toad_reg_t));
        if (!chunk->consts) return NULL;
        memcpy(chunk->consts, c.consts, c.const_count * sizeof(toad_reg_t));
        chunk->const_count = c.const_count;
    }
    if (c.field_count > 0) {
        chunk->field_sites = (toad_vm_field_site_t *)mem_alloc(arena, c.field_count * sizeof(toad_vm_field_site_t));
        if (!chunk->field_sites) return NULL;
        memcpy(chunk->field_sites, c.field_sites, c.field_count * sizeof(toad_vm_field_site_t));
        chunk->num_fields = c.field_count;
    }
    if (c.for_meta_count > 0) {
        chunk->for_meta = (toad_vm_for_meta_t *)mem_alloc(arena, c.for_meta_count * sizeof(toad_vm_for_meta_t));
        if (!chunk->for_meta) return NULL;
        memcpy(chunk->for_meta, c.for_meta, c.for_meta_count * sizeof(toad_vm_for_meta_t));
        chunk->num_for_meta = c.for_meta_count;
    }
    if (c.site_count > 0) {
        chunk->sites = (toad_vm_site_t *)mem_alloc(arena, c.site_count * sizeof(toad_vm_site_t));
        if (!chunk->sites) return NULL;
        memcpy(chunk->sites, c.sites, c.site_count * sizeof(toad_vm_site_t));
        chunk->site_count = c.site_count;
    }
    if (c.call_count > 0) {
        chunk->call_sites = (toad_vm_call_site_t *)mem_alloc(arena, c.call_count * sizeof(toad_vm_call_site_t));
        if (!chunk->call_sites) return NULL;
        memcpy(chunk->call_sites, c.call_sites, c.call_count * sizeof(toad_vm_call_site_t));
        chunk->num_calls = c.call_count;
    }

    uint32_t entry_nodes = vm_count_ast_nodes(body);
    if (entry_nodes == 0) entry_nodes = 1;
    if (entry_nodes > UINT16_MAX) entry_nodes = UINT16_MAX;

    chunk->root_node = body;
    chunk->ret_contract = body->annotation;
    for (size_t i = 0; i < argc; ++i) {
        chunk->param_contracts[i] = param_contracts[i];
        chunk->param_sites[i] = param_sites[i];
        chunk->param_prims[i] = param_prims[i];
    }
    chunk->math_mask = c.math_mask;
    chunk->entry_nodes = (uint16_t)entry_nodes;
    chunk->num_regs = c.max_regs;
    chunk->last_reg = c.last_reg;
    chunk->is_func = 1;
    chunk->is_method = (uint8_t)(is_method != 0);
    chunk->is_generic = is_generic;
    chunk->param_count = (uint8_t)argc;
    chunk->has_param_contracts = has_param_contracts;
    chunk->ret_prim = ret_prim;
    return chunk;
}

int toad_vm_compile_ephemeral_func(toad_vm_ephemeral_chunk_t *out,
                                   const toad_node_t *body,
                                   toad_node_t **params, size_t argc,
                                   int allow_upvals) {
    if (!out || !body) return 0;

    vm_compiler_t c;
    uint8_t ret_prim = VM_PRIM_ANY;
    uint8_t param_prims[TOAD_VM_MAX_PARAMS] = {0};
    const toad_type_t *param_contracts[TOAD_VM_MAX_PARAMS] = {0};
    const toad_node_t *param_sites[TOAD_VM_MAX_PARAMS] = {0};
    uint8_t has_param_contracts = 0;
    uint8_t is_generic = 0;
    if (!vm_compile_callable_core(&c, body, NULL, params, argc, 0, allow_upvals,
                                  &ret_prim, param_prims, param_contracts,
                                  param_sites, &has_param_contracts, &is_generic) ||
        is_generic)
        return 0;

    if (c.code_count > TOAD_VM_EPH_MAX_CODE ||
        c.const_count > TOAD_VM_EPH_MAX_CONSTS ||
        c.ext_count > TOAD_VM_EPH_MAX_EXT ||
        c.for_meta_count > TOAD_VM_EPH_MAX_META ||
        c.site_count > TOAD_VM_EPH_MAX_SITES ||
        c.call_count > TOAD_VM_EPH_MAX_CALLS ||
        c.field_count > 0)
        return 0;

    toad_bc_chunk_t *chunk = &out->chunk;
    memset(chunk, 0, sizeof(*chunk));

    memcpy(out->code, c.code, c.code_count * sizeof(uint32_t));
    chunk->code = out->code;
    chunk->code_count = c.code_count;

    if (c.const_count > 0) {
        memcpy(out->consts, c.consts, c.const_count * sizeof(toad_reg_t));
        chunk->consts = out->consts;
        chunk->const_count = c.const_count;
    }
    if (c.ext_count > 0) {
        memcpy(out->ext_vars, c.ext_vars, c.ext_count * sizeof(toad_vm_ext_var_t));
        chunk->ext_vars = out->ext_vars;
        chunk->num_ext = c.ext_count;
    }
    if (c.for_meta_count > 0) {
        memcpy(out->for_meta, c.for_meta, c.for_meta_count * sizeof(toad_vm_for_meta_t));
        chunk->for_meta = out->for_meta;
        chunk->num_for_meta = c.for_meta_count;
    }
    if (c.site_count > 0) {
        memcpy(out->sites, c.sites, c.site_count * sizeof(toad_vm_site_t));
        chunk->sites = out->sites;
        chunk->site_count = c.site_count;
    }
    if (c.call_count > 0) {
        memcpy(out->call_sites, c.call_sites, c.call_count * sizeof(toad_vm_call_site_t));
        chunk->call_sites = out->call_sites;
        chunk->num_calls = c.call_count;
    }

    uint32_t entry_nodes = vm_count_ast_nodes(body);
    if (entry_nodes == 0) entry_nodes = 1;
    if (entry_nodes > UINT16_MAX) entry_nodes = UINT16_MAX;

    chunk->root_node = body;
    chunk->ret_contract = body->annotation;
    for (size_t i = 0; i < argc; ++i) {
        chunk->param_contracts[i] = param_contracts[i];
        chunk->param_sites[i] = param_sites[i];
        chunk->param_prims[i] = param_prims[i];
    }
    chunk->math_mask = c.math_mask;
    chunk->entry_nodes = (uint16_t)entry_nodes;
    chunk->num_regs = c.max_regs;
    chunk->last_reg = c.last_reg;
    chunk->is_func = 1;
    chunk->is_method = 0;
    chunk->param_count = (uint8_t)argc;
    chunk->has_param_contracts = has_param_contracts;
    chunk->ret_prim = ret_prim;
    return 1;
}

static toad_bc_chunk_t *vm_compile_func(toad_node_t *fn_node) {
    if (!fn_node || (fn_node->type != TOAD_NODE_FUNCTION_DEFINITION &&
                     fn_node->type != TOAD_NODE_FUNCTION_EXPRESSION))
        return NULL;
    return vm_compile_callable(fn_node->data.func_def.body,
                               fn_node->type == TOAD_NODE_FUNCTION_DEFINITION
                                   ? fn_node->data.func_def.name : NULL,
                               fn_node->data.func_def.arg_params,
                               fn_node->data.func_def.arg_count, 0);
}

static toad_bc_chunk_t *vm_materialize_coro_chunk(const vm_compiler_t *c,
                                                  const toad_node_t *body,
                                                  const char *const *param_names,
                                                  size_t argc,
                                                  int is_generator,
                                                  int is_async_fn,
                                                  uint8_t yield_prim,
                                                  uint8_t ret_prim,
                                                  uint8_t send_prim) {
    mem_pool_t *arena = body->arena;
    toad_bc_chunk_t *chunk = (toad_bc_chunk_t *)mem_alloc(arena, sizeof(toad_bc_chunk_t));
    if (!chunk) return NULL;
    memset(chunk, 0, sizeof(*chunk));

    chunk->code = (uint32_t *)mem_alloc(arena, c->code_count * sizeof(uint32_t));
    if (!chunk->code) return NULL;
    memcpy(chunk->code, c->code, c->code_count * sizeof(uint32_t));
    chunk->code_count = c->code_count;

    if (c->const_count > 0) {
        chunk->consts = (toad_reg_t *)mem_alloc(arena, c->const_count * sizeof(toad_reg_t));
        if (!chunk->consts) return NULL;
        memcpy(chunk->consts, c->consts, c->const_count * sizeof(toad_reg_t));
        chunk->const_count = c->const_count;
    }
    if (c->ext_count > 0) {
        chunk->ext_vars = (toad_vm_ext_var_t *)mem_alloc(arena, c->ext_count * sizeof(toad_vm_ext_var_t));
        if (!chunk->ext_vars) return NULL;
        memcpy(chunk->ext_vars, c->ext_vars, c->ext_count * sizeof(toad_vm_ext_var_t));
        chunk->num_ext = c->ext_count;
    }
    if (c->for_meta_count > 0) {
        chunk->for_meta = (toad_vm_for_meta_t *)mem_alloc(arena, c->for_meta_count * sizeof(toad_vm_for_meta_t));
        if (!chunk->for_meta) return NULL;
        memcpy(chunk->for_meta, c->for_meta, c->for_meta_count * sizeof(toad_vm_for_meta_t));
        chunk->num_for_meta = c->for_meta_count;
    }
    if (c->site_count > 0) {
        chunk->sites = (toad_vm_site_t *)mem_alloc(arena, c->site_count * sizeof(toad_vm_site_t));
        if (!chunk->sites) return NULL;
        memcpy(chunk->sites, c->sites, c->site_count * sizeof(toad_vm_site_t));
        chunk->site_count = c->site_count;
    }
    if (c->await_count > 0) {
        chunk->await_sites = (toad_vm_await_site_t *)mem_alloc(arena, c->await_count * sizeof(toad_vm_await_site_t));
        if (!chunk->await_sites) return NULL;
        memcpy(chunk->await_sites, c->await_sites, c->await_count * sizeof(toad_vm_await_site_t));
        chunk->num_awaits = c->await_count;
    }
    if (c->try_count > 0) {
        chunk->try_handlers = (toad_vm_try_handler_t *)mem_alloc(arena, c->try_count * sizeof(toad_vm_try_handler_t));
        if (!chunk->try_handlers) return NULL;
        memcpy(chunk->try_handlers, c->try_handlers, c->try_count * sizeof(toad_vm_try_handler_t));
        chunk->num_try = c->try_count;
    }

    uint32_t entry_nodes = vm_count_ast_nodes(body);
    if (entry_nodes == 0) entry_nodes = 1;
    if (entry_nodes > UINT16_MAX) entry_nodes = UINT16_MAX;

    chunk->root_node = body;
    chunk->ret_contract = body->annotation;
    for (size_t i = 0; i < argc; ++i) chunk->param_names[i] = param_names[i];
    chunk->math_mask = c->math_mask;
    chunk->entry_nodes = (uint16_t)entry_nodes;
    chunk->num_regs = c->max_regs;
    chunk->last_reg = c->last_reg;
    chunk->is_func = 0;
    chunk->is_generator = (uint8_t)(is_generator != 0);
    chunk->is_async_fn = (uint8_t)(is_async_fn != 0);
    chunk->param_count = (uint8_t)argc;
    chunk->yield_prim = yield_prim;
    chunk->ret_prim = ret_prim;
    chunk->send_prim = send_prim;
    return chunk;
}

static toad_bc_chunk_t *vm_compile_generator(toad_node_t *fn_node) {
    if (!fn_node || (fn_node->type != TOAD_NODE_FUNCTION_DEFINITION &&
                     fn_node->type != TOAD_NODE_GENERATOR_FUNCTION &&
                     fn_node->type != TOAD_NODE_FUNCTION_EXPRESSION))
        return NULL;
    toad_node_t *body = fn_node->data.func_def.body;
    if (!body || body->type != TOAD_NODE_BLOCK || !body->arena ||
        !body->data.block.is_generator || body->data.block.has_var ||
        body->data.block.has_named_functions || body->type_args != NULL)
        return NULL;

    size_t argc = fn_node->data.func_def.arg_count;
    toad_node_t **params = fn_node->data.func_def.arg_params;
    if (argc > TOAD_VM_MAX_PARAMS) return NULL;

    uint8_t yield_prim = VM_PRIM_ANY;
    uint8_t ret_prim = VM_PRIM_ANY;
    uint8_t send_prim = VM_PRIM_ANY;
    const toad_type_t *ann = body->annotation;
    if (ann) {
        if (toad_is_guard(ann)) return NULL;
        const toad_type_t *y_type = ann->children;
        const toad_type_t *r_type = y_type ? y_type->next : NULL;
        const toad_type_t *n_type = r_type ? r_type->next : NULL;
        if (y_type && !vm_classify_prim_contract(y_type, &yield_prim)) return NULL;
        if (r_type) {
            if (r_type->kind == TOAD_TYPE_NAME && !r_type->children && !r_type->result &&
                r_type->name && strcmp(r_type->name, "void") == 0) {
                ret_prim = VM_PRIM_VOID;
            } else if (!vm_classify_prim_contract(r_type, &ret_prim)) {
                return NULL;
            }
        }
        if (n_type && !vm_classify_prim_contract(n_type, &send_prim)) return NULL;
    }

    vm_compiler_t c;
    vm_compiler_init(&c, body->arena, 1, 0, 1, fn_node->data.func_def.name);
    c.is_generator = 1;
    c.allow_await = body->data.block.is_async_body != 0;
    c.allow_try = 1;
    c.send_prim = send_prim;

    const char *param_names[TOAD_VM_MAX_PARAMS] = {0};
    for (size_t i = 0; i < argc; ++i) {
        toad_node_t *p = params ? params[i] : NULL;
        if (!p || p->type != TOAD_NODE_VARIABLE || !p->data.variable.name ||
            p->optional_parameter)
            return NULL;
        uint8_t pprim = VM_PRIM_ANY;
        if (!vm_classify_prim_contract(p->annotation, &pprim)) return NULL;
        int lidx = vm_reserve_local(&c, p->data.variable.name, 0, p->annotation);
        if (lidx < 0 || c.failed) return NULL;
        c.locals[lidx].is_uninitialized = 0;
        param_names[i] = p->data.variable.name;
    }

    c.last_reg = vm_alloc_reg(&c);
    if (c.failed) return NULL;

    int saved_locals = c.local_count;
    uint8_t saved_top = c.reg_top;
    int pushed = body->data.block.has_lexical_declarations;
    if (pushed) {
        c.scope_depth++;
        vm_prescan_block_lexicals(&c, body);
    }
    for (size_t i = 0; i < body->data.block.count && !c.failed; ++i)
        vm_compile_stmt(&c, body->data.block.statements[i], 0, c.last_reg);
    if (pushed) c.scope_depth--;
    c.local_count = saved_locals;
    c.reg_top = saved_top;

    if (c.failed) return NULL;
    if (c.code_count == 0 || VM_OP(c.code[c.code_count - 1]) != VM_OP_RETURN) {
        vm_emit_load_const(&c, c.last_reg, vm_reg_null());
        vm_emit(&c, VM_INS_ABC(VM_OP_RETURN, c.last_reg, 0, 0), body);
    }
    if (c.failed || c.code_count == 0 || c.vec_count > 0 ||
        c.obj_count > 0 || c.field_count > 0 || c.call_count > 0)
        return NULL;

    return vm_materialize_coro_chunk(&c, body, param_names, argc,
                                     1, 0, yield_prim, ret_prim, send_prim);
}

static toad_bc_chunk_t *vm_compile_async_body(toad_node_t *body) {
    if (!body || body->type != TOAD_NODE_BLOCK || !body->arena ||
        body->data.block.is_generator || body->data.block.has_var ||
        body->data.block.has_named_functions || body->type_args != NULL)
        return NULL;

    uint8_t ret_prim = VM_PRIM_ANY;
    if (body->annotation) {
        if (toad_is_guard(body->annotation)) return NULL;
        const toad_type_t *raw = body->data.block.is_async_body
                                     ? body->annotation->children
                                     : body->annotation;
        if (raw) {
            if (toad_is_guard(raw)) return NULL;
            if (raw->kind == TOAD_TYPE_NAME && !raw->children && !raw->result &&
                raw->name && strcmp(raw->name, "void") == 0) {
                ret_prim = VM_PRIM_VOID;
            } else if (!vm_classify_prim_contract(raw, &ret_prim)) {
                return NULL;
            }
        }
    }

    vm_compiler_t c;
    vm_compiler_init(&c, body->arena, 1, 0, 1, NULL);
    c.is_async_fn = 1;
    c.allow_await = 1;
    c.allow_try = 1;

    c.last_reg = vm_alloc_reg(&c);
    if (c.failed) return NULL;

    int saved_locals = c.local_count;
    uint8_t saved_top = c.reg_top;
    int pushed = body->data.block.has_lexical_declarations;
    if (pushed) {
        c.scope_depth++;
        vm_prescan_block_lexicals(&c, body);
    }
    for (size_t i = 0; i < body->data.block.count && !c.failed; ++i)
        vm_compile_stmt(&c, body->data.block.statements[i], 0, c.last_reg);
    if (pushed) c.scope_depth--;
    c.local_count = saved_locals;
    c.reg_top = saved_top;

    if (c.failed) return NULL;
    if (c.code_count == 0 || VM_OP(c.code[c.code_count - 1]) != VM_OP_RETURN) {
        vm_emit_load_const(&c, c.last_reg,
                           ret_prim == VM_PRIM_VOID ? vm_reg_null() : vm_reg_num(0.0));
        vm_emit(&c, VM_INS_ABC(VM_OP_RETURN, c.last_reg, 0, 0), body);
    }
    if (c.failed || c.code_count == 0 || c.vec_count > 0 ||
        c.obj_count > 0 || c.field_count > 0 || c.call_count > 0)
        return NULL;

    return vm_materialize_coro_chunk(&c, body, NULL, 0,
                                     0, 1, VM_PRIM_ANY, ret_prim, VM_PRIM_ANY);
}

const toad_bc_chunk_t *toad_vm_compile_async_body(toad_node_t *body) {
#if TOAD_VM_ENABLED
    if (!body || !toad_vm_is_enabled() || body->type != TOAD_NODE_BLOCK) return NULL;
    if (body->data.block.bytecode) return body->data.block.bytecode;
    toad_bc_chunk_t *chunk = vm_compile_async_body(body);
    if (chunk) body->data.block.bytecode = chunk;
    return chunk;
#else
    (void)body;
    return NULL;
#endif
}

static toad_bc_chunk_t *vm_compile_method(toad_node_t *method_node) {
    if (!method_node || method_node->type != TOAD_NODE_METHOD) return NULL;
    if (method_node->data.method.is_static || method_node->data.method.is_abstract) return NULL;
    const char *name = method_node->data.method.name;
    if (!name || !*name || strcmp(name, "constructor") == 0)
        return NULL;
    return vm_compile_callable(method_node->data.method.body, name,
                               method_node->data.method.arg_params,
                               method_node->data.method.arg_count, 1);
}

static void vm_compile_walk(toad_node_t *node) {
    if (!node) return;
    switch (node->type) {
        case TOAD_NODE_FOR: {
            toad_bc_chunk_t *chunk = vm_compile_loop(node);
            if (chunk) {
                node->data.for_loop.bytecode = chunk;
                return; /* Outer chunk already compiles any nested loops inside */
            }
            vm_compile_walk(node->data.for_loop.body);
            return;
        }
        case TOAD_NODE_WHILE: {
            toad_bc_chunk_t *chunk = vm_compile_loop(node);
            if (chunk) {
                node->data.while_loop.bytecode = chunk;
                return;
            }
            vm_compile_walk(node->data.while_loop.body);
            return;
        }
        case TOAD_NODE_BLOCK:
            if (node->data.block.is_generator || node->data.block.is_async_body) return;
            for (size_t i = 0; i < node->data.block.count; ++i)
                vm_compile_walk(node->data.block.statements[i]);
            return;
        case TOAD_NODE_IF:
            vm_compile_walk(node->data.if_stmt.if_branch);
            vm_compile_walk(node->data.if_stmt.else_branch);
            return;
        case TOAD_NODE_DO_WHILE:
            vm_compile_walk(node->data.do_while.body);
            return;
        case TOAD_NODE_FOR_IN: {
            toad_bc_chunk_t *chunk = vm_compile_loop(node);
            if (chunk) {
                node->data.for_in.bytecode = chunk;
                return;
            }
            vm_compile_walk(node->data.for_in.body);
            return;
        }
        case TOAD_NODE_SWITCH:
            for (size_t i = 0; i < node->data.switch_stmt.case_count; ++i)
                vm_compile_walk(node->data.switch_stmt.cases[i * 2 + 1]);
            vm_compile_walk(node->data.switch_stmt.default_case);
            return;
        case TOAD_NODE_TRY_CATCH:
            vm_compile_walk(node->data.try_catch.try_body);
            vm_compile_walk(node->data.try_catch.catch_body);
            vm_compile_walk(node->data.try_catch.finally_body);
            return;
        case TOAD_NODE_GENERATOR_FUNCTION:
        case TOAD_NODE_FUNCTION_DEFINITION:
            if (node->data.func_def.body &&
                node->data.func_def.body->type == TOAD_NODE_BLOCK) {
                toad_node_t *fbody = node->data.func_def.body;
                if (fbody->data.block.is_generator) {
                    toad_bc_chunk_t *gchunk = vm_compile_generator(node);
                    if (gchunk) fbody->data.block.bytecode = gchunk;
                } else if (toad_async_wrapper(fbody)) {
                    const toad_node_t *call = fbody->data.block.statements[0]->data.flow.value;
                    if (call->data.function.arg_count == 1 && call->data.function.args[0] &&
                        call->data.function.args[0]->type == TOAD_NODE_FUNCTION_EXPRESSION &&
                        call->data.function.args[0]->data.func_def.body) {
                        (void)toad_vm_compile_async_body(call->data.function.args[0]->data.func_def.body);
                    }
                } else if (fbody->data.block.is_async_body) {
                    (void)toad_vm_compile_async_body(fbody);
                } else {
                    toad_bc_chunk_t *fchunk = vm_compile_func(node);
                    if (fchunk) fbody->data.block.bytecode = fchunk;
                    /* Also compile inner loops for AST fallback (e.g. non-scalar callers) */
                    vm_compile_walk(fbody);
                }
            }
            return;
        case TOAD_NODE_FUNCTION_EXPRESSION:
            if (node->data.func_def.body &&
                node->data.func_def.body->type == TOAD_NODE_BLOCK) {
                toad_node_t *fbody = node->data.func_def.body;
                if (fbody->data.block.is_generator) {
                    toad_bc_chunk_t *gchunk = vm_compile_generator(node);
                    if (gchunk) fbody->data.block.bytecode = gchunk;
                } else if (toad_async_wrapper(fbody)) {
                    const toad_node_t *call = fbody->data.block.statements[0]->data.flow.value;
                    if (call->data.function.arg_count == 1 && call->data.function.args[0] &&
                        call->data.function.args[0]->type == TOAD_NODE_FUNCTION_EXPRESSION &&
                        call->data.function.args[0]->data.func_def.body) {
                        (void)toad_vm_compile_async_body(call->data.function.args[0]->data.func_def.body);
                    }
                } else if (fbody->data.block.is_async_body) {
                    (void)toad_vm_compile_async_body(fbody);
                } else {
                    vm_compile_walk(fbody);
                }
            }
            return;
        case TOAD_NODE_CLASS_DEF:
            vm_compile_walk(node->data.class_def.constructor);
            for (size_t i = 0; i < node->data.class_def.method_count; ++i)
                vm_compile_walk(node->data.class_def.methods[i]);
            for (size_t i = 0; i < node->data.class_def.static_method_count; ++i)
                vm_compile_walk(node->data.class_def.static_methods[i]);
            return;
        case TOAD_NODE_METHOD:
            if (node->data.method.body &&
                node->data.method.body->type == TOAD_NODE_BLOCK &&
                !node->data.method.body->data.block.is_generator &&
                !node->data.method.body->data.block.is_async_body) {
                toad_bc_chunk_t *mchunk = vm_compile_method(node);
                if (mchunk)
                    node->data.method.body->data.block.bytecode = mchunk;
                vm_compile_walk(node->data.method.body);
            }
            return;
        default:
            return;
    }
}

void toad_vm_compile_tree(toad_node_t *root) {
#if TOAD_VM_ENABLED
    if (!root || !toad_vm_is_enabled()) return;
    vm_compile_walk(root);
#else
    (void)root;
#endif
}
