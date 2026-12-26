/**
 * @file internal.h
 * @brief Internal shared header for engine modules
 *
 * This header is used by the split source files (toad_core.c,
 * toad_math.c, finance.c, toad_ta.c, registry.c,
 * and toad_mod_*.c modules) to share internal types, helpers, and
 * declarations.
 */

#ifndef TOAD_INTERNAL_H
#define TOAD_INTERNAL_H

#include <toad/engine.h>
#include <toad/detail/evaluation.h>
#include "grammar/accessor.h"
#include "grammar/binding.h"
#include <toad/class.h>
#include <toad/module.h>
#include <toad/types.h>
#include <toad/simd.h>
#include "memory/buffer.h"
#include "core/tstr.h"


#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static inline int toad_is_oop_value(toad_value_type_t type) {
    return type == TOAD_VAL_CLASS || type == TOAD_VAL_INSTANCE || type == TOAD_VAL_BOUND_METHOD;
}
static inline toad_value_t eval_static_method_value(const toad_func_t *method) {
    toad_value_t value = {.type = TOAD_VAL_FUNCTION};
    value.data.function.arg_params = method->data.script.arg_params;
    value.data.function.body = method->data.script.body;
    value.data.function.closure_env = method->closure_env;
    value.data.function.owner_class = method->owner_class;
    toad_func_set_meta(&value, method->data.script.arg_count,
                       method->access_level, method->is_static_method);
    return toad_value_retain(value);
}
struct hash_map;
size_t toad_table_storage_bytes(const struct hash_map *map);
size_t toad_object_storage_bytes(toad_value_t value);
mem_buffer_t *toad_object_storage(toad_value_t value);
void toad_object_set_storage(toad_value_t value, mem_buffer_t *storage);
static inline int toad_is_predicate(const toad_type_t *type) {
    return type && type->kind == TOAD_TYPE_NAME && (type->qualifiers & TOAD_TYPE_PREDICATE) &&
           type->children && type->result;
}

static inline int toad_is_assertion(const toad_type_t *type) {
    return type && type->kind == TOAD_TYPE_NAME && (type->qualifiers & TOAD_TYPE_ASSERTS) &&
           type->result;
}

static inline int toad_is_guard(const toad_type_t *type) {
    return toad_is_predicate(type) || toad_is_assertion(type);
}

int toad_type_accepts(const toad_type_t *type, toad_value_t value, toad_env_t *env);
const toad_type_t *toad_active_type(const toad_type_t *contract, toad_value_t value,
                                    toad_env_t *env);
/* A variadic tuple stores its fixed prefix in children and the trailing
 * array type in result. The tail can repeat without creating a cyclic AST. */
static inline toad_type_t *toad_tuple_tail(const toad_type_t *tuple) {
    return tuple && tuple->kind == TOAD_TYPE_TUPLE && tuple->result
               ? tuple->result->children : NULL;
}
int toad_check_resize(toad_env_t *env, const toad_node_t *site, const char *name,
                      const toad_type_t *type, toad_value_t current, const toad_value_t *items,
                      size_t count, int push);
int toad_pattern_selects_key(const toad_node_t *pattern, const char *key);
toad_value_t toad_restore_packed_integer(const toad_type_t *type, toad_value_t value,
                                           toad_env_t *env);
int toad_type_wants_integer(const toad_type_t *type);
int toad_type_needs_object_materialize(const toad_type_t *type, toad_env_t *env);
int toad_materialize_elements(const toad_type_t *type, toad_value_t *owned, toad_env_t *env);
/* Validate a length-delimited string and return a caller-owned C key. */
char *toad_copy_map_key(const toad_node_t *node, toad_env_t *env, vstr text);
int toad_map_is_enum(const toad_value_t *map);
void toad_map_freeze_enum(toad_value_t *map);
char *toad_property_key(toad_value_t value, toad_env_t *env);
int toad_project_element(toad_env_t *env, const toad_node_t *site, const char *name,
                         const toad_type_t **type, toad_value_t current, const char *key,
                         size_t index, int writing);
int toad_check_element(toad_env_t *env, const toad_node_t *site, const char *name,
                       const char *key, size_t index, toad_value_t value);
int toad_env_annotate(toad_env_t *env, const char *name, const toad_type_t *type);
const toad_type_t *toad_env_annotation(toad_env_t *env, const char *name);
int toad_calls_retained_generic(toad_env_t *env, const toad_node_t *site);
int toad_check_types(toad_node_t *root, toad_env_t *env, mem_pool_t *scratch, char *error, size_t size);
toad_type_t *toad_type_copy(const toad_type_t *src, mem_pool_t *pool);
const toad_type_t *toad_env_type_arguments(const toad_env_t *env);
int toad_type_needs_bindings(const toad_type_t *types);
/* A non-null view borrows its operands from the live call frame. Only
 * use it for checks completed before releasing that frame. */
const toad_type_t *toad_bind_contract(const toad_type_t *type, toad_env_t *env, mem_pool_t *arena,
                                       toad_type_t *view);
toad_type_t *toad_copy_type_arguments(const toad_type_t *types, toad_env_t *caller,
                                      mem_pool_t *arena);

/* Shared inline call-frame slot geometry (used by runtime.c and resolve.c). */
enum { TOAD_FRAME_SLOTS = 6, TOAD_FRAME_NAME_BYTES = 24 };

void toad_resolve_slots(toad_node_t *root);

/* Micro-VM fast math IDs and internal entry points */
typedef enum {
    TOAD_FAST_MATH_SIN = 0,
    TOAD_FAST_MATH_COS,
    TOAD_FAST_MATH_TAN,
    TOAD_FAST_MATH_SQRT,
    TOAD_FAST_MATH_ABS,
    TOAD_FAST_MATH_EXP,
    TOAD_FAST_MATH_LOG,
    TOAD_FAST_MATH_CEIL,
    TOAD_FAST_MATH_FLOOR,
    TOAD_FAST_MATH_ROUND,
    TOAD_FAST_MATH_MIN,
    TOAD_FAST_MATH_MAX,
    TOAD_FAST_MATH_COUNT
} toad_fast_math_id_t;

toad_builtin_fn toad_math_fast_fn(int id);
toad_builtin_fn toad_resolve_unshadowed_builtin(toad_env_t *env, const char *name);

typedef struct {
    toad_value_t *slot_val;
    uint64_t *entry_rev;
    bool *cmeta_bool_slot;
    uint8_t is_cmeta_bool;
    uint8_t prim;
    uint8_t pad[6];
} toad_vm_field_binding_t;

int toad_instance_bind_vm_scalar_field(toad_instance_t *instance, const char *name,
                                       toad_class_t *current_class,
                                       const toad_node_t *receiver_node, int for_write,
                                       toad_vm_field_binding_t *out);
int toad_instance_bind_vm_property(toad_instance_t *instance, const char *name,
                                   toad_class_t *current_class,
                                   const toad_node_t *receiver_node,
                                   int for_read, int for_write,
                                   toad_func_t **out_getter,
                                   toad_func_t **out_setter);
toad_func_t *toad_class_resolve_vm_method(toad_class_t *start_class,
                                          toad_instance_t *instance, const char *name,
                                          size_t argc, toad_class_t *caller_class,
                                          const toad_node_t *receiver_node);

struct toad_vm_coro_state_s;
void toad_vm_compile_tree(toad_node_t *root);
const struct toad_bc_chunk_s *toad_vm_compile_async_body(toad_node_t *body);
int toad_vm_exec_loop(const struct toad_bc_chunk_s *chunk, toad_env_t *env,
                      toad_value_t *out);
int toad_vm_exec_for_of(const struct toad_bc_chunk_s *chunk, toad_value_t *collection,
                        toad_env_t *env, toad_value_t *out);
int toad_vm_exec_func(const struct toad_bc_chunk_s *chunk, toad_func_t *func,
                      toad_instance_t *receiver,
                      const toad_type_t *site_type_args,
                      size_t argc, const toad_value_t *args,
                      toad_env_t *caller_env, toad_value_t *out);
struct toad_vm_coro_state_s *toad_vm_coro_create(const struct toad_bc_chunk_s *chunk,
                                                 toad_env_t *frame);
int toad_vm_coro_step(struct toad_vm_coro_state_s *coro, toad_generator_action_t action,
                      toad_value_t input, const toad_type_t *contract,
                      toad_env_t *caller, toad_value_t *out);
void toad_vm_coro_destroy(struct toad_vm_coro_state_s *coro);
size_t toad_vm_coro_bytes(const struct toad_vm_coro_state_s *coro);
toad_value_t eval_vm_await_target(const toad_node_t *expr, size_t argc,
                                  toad_value_t *args, toad_env_t *env);
void toad_vm_set_enabled(int enabled);
int toad_vm_is_enabled(void);

/* Internal registry */
void toad_registry_init(void);
toad_builtin_fn toad_registry_find(const char *name);
toad_value_t toad_env_eval_node(const toad_node_t *node, toad_env_t *env);
toad_env_t *toad_env_snapshot(toad_env_t *env);
toad_env_t *toad_capture_function(toad_env_t *env, const toad_node_t *node);
toad_value_t *toad_map_storage_get_ptr(const void *htab, const char *key);
size_t toad_map_storage_count(const void *htab);
int toad_has_any_stream_map(void);
int toad_instance_get_field_with_access(toad_instance_t *instance, const char *name,
                                        toad_value_t *out_value, int *out_access,
                                        toad_class_t **out_owner);
int toad_class_get_instance_field_meta(toad_class_t *klass, const char *name,
                                       size_t *out_index, int *out_access,
                                       toad_class_t **out_owner,
                                       const char **out_declared_type);
int toad_instance_set_field_at_checked(toad_instance_t *instance, size_t index,
                                       int has_index, const char *name,
                                       const char *declared_type, toad_value_t value,
                                       char *error_msg, size_t error_msg_len);
int toad_env_assign_scalar(toad_env_t *env, const char *name, toad_value_t value);
int toad_env_move_object(toad_env_t *env, const char *name, toad_value_t *value, toad_value_t *out);
int toad_env_bind_local_move(toad_env_t *env, const char *name, toad_value_t *value, int is_constant);
static inline int toad_value_is_movable_container(const toad_value_t *v) {
    if (!v || v->ownership != TOAD_VALUE_OWNED || v->storage != NULL) return 0;
    if (v->type == TOAD_VAL_OBJECT || v->type == TOAD_VAL_MAP)
        return v->data.map.htab != NULL;
    if (v->type == TOAD_VAL_LIST || v->type == TOAD_VAL_SET)
        return v->data.list.count == 0 || v->data.list.heap_owned;
    return 0;
}
int toad_env_update_scalar(toad_env_t *env, const char *name, int op, toad_value_t rhs,
                           int postfix, toad_value_t *out);
int toad_env_bind_constant_borrowed_if_absent(toad_env_t *env, const char *name,
                                              toad_value_t value);
toad_env_t *toad_env_new_capture_scope(toad_env_t *env);
int toad_env_attach_object(toad_env_t *scope, toad_value_t object);
int toad_env_retain_class(toad_env_t *scope, toad_class_t *klass);
toad_value_t toad_call_promise(toad_env_t *env, const toad_node_t *site,
                               const char *name, size_t argc, toad_value_t *args);
int toad_initializer_uses_receiver(const toad_node_t *node);
toad_env_t *eval_alloc_block_scope(toad_env_t *parent);
void eval_free_block_scope(toad_env_t *parent, toad_env_t *child);
int toad_env_lookup(toad_env_t *env, const char *name, toad_value_t *out);
toad_env_t *toad_env_function_scope(toad_env_t *env);
int toad_env_reserve_lexical(toad_env_t *env, const char *name);
int toad_env_next_iteration(toad_env_t *env, const char *name, int copy);
int toad_env_has_captured_locals(const toad_env_t *env);
void toad_env_init_block(toad_env_t *env, toad_env_t *parent);
void toad_release_function_binding(toad_env_t *scope);
int toad_env_select_collection(toad_env_t *env, const char *name, uint64_t *revision);
int toad_env_select_index(toad_env_t *env, const char *name, uint64_t *revision,
                          toad_value_t *borrowed);
toad_value_t *toad_env_edit_collection(toad_env_t *env, const char *name, uint64_t revision);
static inline int toad_size_add(size_t left, size_t right, size_t *out) {
    if (!out || right > SIZE_MAX - left) return 0;
    *out = left + right;
    return 1;
}

static inline int toad_size_mul(size_t left, size_t right, size_t *out) {
    if (!out || (left != 0 && right > SIZE_MAX / left)) return 0;
    *out = left * right;
    return 1;
}

static inline int toad_fits_vector(toad_value_t item) {
    return item.type == TOAD_VAL_NUMBER ||
           (item.type == TOAD_VAL_INTEGER && item.data.integer >= -INT64_C(9007199254740991) &&
            item.data.integer <= INT64_C(9007199254740991));
}
int toad_vector_extend(toad_value_t *vec, const toad_value_t *args, size_t count,
                       mem_pool_t *arena, int pack_integers);
int toad_alloc_vector(mem_pool_t *pool, size_t length, size_t capacity, toad_value_t *out);
int toad_list_reserve(toad_value_t *list, size_t capacity);
int toad_list_push_owned(toad_value_t *list, toad_value_t *item);
int toad_list_set(toad_value_t *list, size_t index, toad_value_t value);
int toad_env_bind_constant(toad_env_t *env, const char *name, toad_value_t value);
int toad_env_binding_is_constant(toad_env_t *env, const char *name, int local_only);
void toad_env_set_local_borrowed(toad_env_t *env, const char *name,
                                   toad_value_t value);
toad_value_t throw_error(toad_env_t *env, const toad_node_t *node, const char *fmt, ...);
toad_value_t throw_method_access_error(toad_env_t *env, const toad_node_t *node,
                                         const char *method_name,
                                         toad_func_t *method);
toad_value_t throw_field_access_error(toad_env_t *env, const toad_node_t *node,
                                        const char *field_name, int access_level);
const char *type_name(int type);
double val_to_double(toad_value_t val);
int values_match(toad_value_t lhs, toad_value_t rhs);
toad_value_t eval_script_function(toad_func_t *func, size_t argc,
                                    toad_value_t *args, toad_env_t *parent_env,
                                    toad_env_t *caller_env);
int eval_checked_arguments(const toad_node_t *node, toad_env_t *env,
                           const toad_value_t *args, size_t count);
int eval_may_rebind(const toad_node_t *node);
size_t eval_last_rebinding_arg(toad_node_t *const *nodes, size_t count);
int eval_preserve_borrowed(toad_value_t *value, toad_env_t *env);
enum { TOAD_INLINE_ARGS = 2 };
toad_value_t *eval_call_args_borrow(toad_node_t **nodes, size_t count, toad_env_t *env,
                                    size_t *out_count, toad_value_t *buffer, int borrow_fn_idx);
toad_value_t *eval_call_args(toad_node_t **nodes, size_t count, toad_env_t *env,
                             size_t *out_count, toad_value_t *buffer);
toad_func_t *toad_call_cache_lookup_func(toad_env_t *env, const char *name);
int eval_save_spread(toad_value_t *source, const toad_node_t *node, toad_env_t *env);
toad_value_t *eval_expand_args(toad_node_t **nodes, size_t count,
                                 toad_env_t *env, size_t *out_count);
toad_class_t *eval_current_class(toad_env_t *env);
typedef struct toad_property_s {
    const char *name;
    toad_func_t *getter;
    toad_func_t *setter;
    struct toad_property_s *next;
} toad_property_t;
int toad_class_register_method(toad_class_t *klass, const char *name, toad_func_t *method, int is_static);
int toad_class_declares_abstract(toad_class_t *klass, toad_func_t *signature);
const toad_property_t *toad_class_property(const toad_class_t *klass, const char *name, int is_static);
toad_value_t toad_read_property(const toad_property_t *property, toad_instance_t *instance,
                                toad_env_t *env, const toad_node_t *receiver);
int toad_write_property(const toad_property_t *property, toad_instance_t *instance,
                        toad_value_t *input, toad_env_t *env, const toad_node_t *receiver);
const char *toad_method_parameter_type(const toad_node_t *param);
int toad_class_add_initializer(toad_class_t *klass, toad_node_t *field, toad_env_t *scope);
toad_func_t *toad_class_initializers(const toad_class_t *klass);
int toad_callable_field(toad_class_t *klass, toad_instance_t *instance, const char *name,
                        toad_value_t *callee);
int toad_select_callable_member(toad_value_t receiver, const char *name, const toad_node_t *site,
                                toad_env_t *env, toad_value_t *callee);
int toad_class_link_field_type(toad_class_t *klass, toad_node_t *field);
/* A class annotation lists the optional base, then the implemented
 * interfaces. The checker replaces only the interfaces by their shape. */
static inline toad_type_t *toad_class_base_type(const toad_node_t *definition) {
    return definition && definition->data.class_def.parent_name ? definition->annotation : NULL;
}
static inline toad_type_t *toad_class_interfaces(const toad_node_t *definition) {
    toad_type_t *base = toad_class_base_type(definition);
    return base ? base->next : definition->annotation;
}
void toad_class_link_definition(toad_class_t *klass, toad_node_t *definition);
toad_node_t *toad_class_type_definition(const toad_class_t *klass);
const toad_type_t *toad_instance_type_arguments(const toad_instance_t *instance);
const toad_type_t *toad_instance_arguments_for(const toad_instance_t *instance,
                                              const toad_class_t *owner);
const toad_type_t *toad_instance_contract(const toad_instance_t *instance, const toad_class_t *owner);
int toad_bind_instance_types(toad_instance_t *instance, const toad_type_t *arguments,
                             toad_env_t *env);
toad_type_t *toad_specialize_instance_types(toad_instance_t *instance, const toad_class_t *owner,
                                            toad_type_t *arguments, toad_type_t *declarations,
                                            toad_type_t **parent_arguments, toad_env_t *env);
void toad_class_link_contract(toad_class_t *klass, toad_type_t *contract);
const toad_type_t *toad_class_contract(const toad_class_t *klass);
int toad_instance_matches_method(toad_instance_t *instance, const toad_type_t *requirement,
                                 toad_env_t *env);
const toad_type_t *toad_member_type(const toad_class_t *owner, const toad_instance_t *instance,
                                    const char *name);
int toad_check_class_write(toad_class_t *owner, const char *name, toad_instance_t *instance, int direct,
                           const toad_node_t *receiver, toad_env_t *env, toad_value_t *owned);
toad_func_t *eval_find_constructor_typed(toad_class_t *klass, size_t argc,
                                           toad_value_t *args);
toad_value_t eval_class_value_instantiation(toad_class_t *klass, const char *class_name,
                                             toad_node_t **args, size_t count,
                                             const toad_node_t *site, toad_env_t *env);
toad_value_t eval_class_instantiation(const toad_node_t *site, toad_env_t *env);
toad_value_t eval_instance_script_method(toad_instance_t *instance,
                                           toad_func_t *method, size_t argc,
                                           toad_value_t *args, toad_env_t *env);
toad_value_t eval_class_def_node(const toad_node_t *node, toad_env_t *env);
int can_access_method(toad_env_t *env, toad_func_t *method,
                      const toad_node_t *object_node);
int can_access_declared_field(toad_env_t *env, toad_class_t *owner_class,
                              int access_level,
                              const toad_node_t *object_node,
                              const char *field_name);

typedef struct {
    const char      *method;
    toad_value_t   obj;
    toad_value_t  *args;
    size_t           argc;
    toad_node_t   *obj_node;
    toad_env_t    *env;
    uint64_t receiver_revision;
    const toad_node_t *site;
    int receiver_owned;
} mc_ctx_t;

toad_value_t eval_call_frame(toad_func_t *func, size_t argc, toad_value_t *args,
                             toad_env_t *parent, toad_env_t *caller, toad_instance_t *instance,
                             const mc_ctx_t *receiver, const toad_node_t *site);
toad_value_t eval_function_value(toad_value_t callee, size_t argc, toad_value_t *args,
                                 toad_env_t *env, const mc_ctx_t *receiver,
                                 const toad_node_t *site);
toad_func_t *toad_registered_function(toad_env_t *env, const char *name, int script_only);
toad_value_t eval_named_call(const char *name, size_t argc, toad_value_t *args,
                             toad_env_t *env, const toad_node_t *site);

typedef enum {
    TOAD_SEQ_NONE, TOAD_SEQ_MAP, TOAD_SEQ_FILTER, TOAD_SEQ_FOREACH, TOAD_SEQ_REDUCE,
    TOAD_SEQ_REDUCE_RIGHT, TOAD_SEQ_EVERY, TOAD_SEQ_SOME, TOAD_SEQ_FIND, TOAD_SEQ_FIND_INDEX,
    TOAD_SEQ_INCLUDES, TOAD_SEQ_AT, TOAD_SEQ_SLICE, TOAD_SEQ_JOIN,
    TOAD_SEQ_FLAT, TOAD_SEQ_FLAT_MAP, TOAD_SEQ_CONCAT, TOAD_SEQ_KEYS, TOAD_SEQ_VALUES,
    TOAD_SEQ_ENTRIES, TOAD_SEQ_TO_REVERSED, TOAD_SEQ_FIND_LAST, TOAD_SEQ_FIND_LAST_INDEX,
    TOAD_SEQ_INDEX_OF, TOAD_SEQ_LAST_INDEX_OF, TOAD_SEQ_SORT
} toad_sequence_op_t;
toad_sequence_op_t toad_sequence_op(const char *method);
int eval_sequence_index(toad_value_t value, size_t length, int clamp, size_t *out);
toad_builtin_fn toad_string_intrinsic(const char *name);
toad_value_t eval_sequence_method(mc_ctx_t *mc, toad_sequence_op_t op);
int toad_vm_exec_vector_seq(toad_sequence_op_t op, toad_value_t source,
                            toad_value_t callback, size_t arity,
                            int has_init, toad_value_t init_val, int pack,
                            const toad_type_t *contract, const toad_node_t *site,
                            toad_env_t *env, toad_value_t *out);
int toad_vm_exec_sort_indices(toad_value_t source, toad_value_t comparator,
                              size_t arity, size_t count, size_t *buffer,
                              size_t **out_indices, const toad_node_t *obj_node,
                              const toad_node_t *site, toad_env_t *env);
toad_value_t toad_enumerate_own(toad_value_t source, toad_sequence_op_t op, toad_env_t *env);
toad_value_t toad_object_has_own(toad_value_t source, toad_value_t key, toad_env_t *env);
toad_value_t toad_collect_iterable(toad_value_t source, const toad_value_t *mapper, int entries,
                                   toad_env_t *env, const toad_node_t *site);
toad_value_t eval_typed_builtin(toad_builtin_fn fn, size_t argc, toad_value_t *args,
                                toad_env_t *env, mem_pool_t *arena, const toad_node_t *site);

/* Direct yields need no separate storage for evaluated operands. */
static inline const toad_node_t *eval_yield_site(const toad_node_t *statement) {
    if (!statement) return NULL;
    const toad_node_t *value = statement;
    switch (statement->type) {
        case TOAD_NODE_ASSIGNMENT:
        case TOAD_NODE_CONSTANT_DECL: value = statement->data.assignment.value; break;
        case TOAD_NODE_DESTRUCTURING_ASSIGNMENT: value = statement->data.destructuring.value; break;
        case TOAD_NODE_FLOW: value = statement->data.flow.value; break;
        case TOAD_NODE_THROW: value = statement->data.throw_stmt.value; break;
        default: break;
    }
    return value && value->type == TOAD_NODE_YIELD ? value : NULL;
}

typedef struct {
    toad_value_t collection;
    toad_map_iter_t map;
    size_t offset;
    int values;
    int exhausted;
} toad_iterator_t;

int eval_iterator_init(toad_iterator_t *it, toad_value_t collection, int values,
                       const toad_node_t *site, toad_env_t *env);
int eval_iterator_next(toad_iterator_t *it, toad_value_t *out, toad_env_t *env);
int eval_iterator_next_raw(toad_iterator_t *it, toad_value_t *out, toad_env_t *env);
void eval_iterator_close(toad_iterator_t *it, toad_env_t *env);
int eval_iteration_bind(const toad_node_t *node, toad_env_t *env, toad_value_t item);
int eval_conditional_binding(const toad_node_t *node, toad_env_t *env, toad_value_t *old);
int eval_condition(const toad_node_t *test, toad_env_t *env);
void eval_begin_scope(toad_env_t *child, toad_env_t *parent);
toad_value_t eval_end_scope(toad_env_t *env, toad_env_t *child, toad_value_t value);
static inline int eval_for_lexical(const toad_node_t *init) {
    if (init && init->type == TOAD_NODE_BLOCK && init->data.block.count)
        init = init->data.block.statements[0];
    return toad_lexical_binding(init);
}
int eval_for_bindings(const toad_node_t *init, toad_env_t *env, int first);
static inline int eval_named_declaration(const toad_node_t *stmt) {
    return stmt && (stmt->type == TOAD_NODE_FUNCTION_DEFINITION ||
                    stmt->type == TOAD_NODE_GENERATOR_FUNCTION);
}
int toad_bind_local_functions(toad_env_t *env, const toad_node_t *block);
int eval_prepare_block(const toad_node_t *node, toad_env_t *env);
int toad_visit_var_names(const toad_node_t *node, void *context, toad_binding_visitor_t visit);
int toad_visit_lexical_names(const toad_node_t *node, void *context, toad_binding_visitor_t visit);
int eval_hoist_vars(const toad_node_t *node, toad_env_t *env);
int toad_env_reserve_var(toad_env_t *env, const char *name);
const toad_node_t *eval_switch_body(const toad_node_t *node, toad_env_t *env);
toad_value_t eval_store_pattern(const toad_node_t *node, toad_env_t *env, toad_value_t value);

typedef struct {
    const toad_node_t *node;
    const char *name;
    char *owned_key;
    size_t index;
    uintptr_t identity;
    uintptr_t field_owner;
    uint64_t field_revision;
    toad_value_type_t kind;
    toad_value_t snapshot;
    const toad_property_t *property;
} toad_write_step_t;

typedef struct toad_write_path_s {
    const char *name;
    uint64_t revision;
    int immutable;
    unsigned char watching;
    unsigned char replaced;
    struct toad_write_path_s **watch_link;
    struct toad_write_path_s *watch_next;
    toad_write_step_t *steps;
    size_t count;
    /* Containers have value semantics. The last object field along the
     * path, if any, owns the suffix that will be written back. */
    size_t first;
    toad_value_t field_owner;
    toad_class_t *declaring_class;
    toad_value_t container;
} toad_write_path_t;

uint64_t toad_read_field_revision(toad_value_t receiver, const char *name,
                                  toad_value_t *value, const void **owner);
void toad_watch_collection(toad_env_t *env, toad_write_path_t *path);
void toad_unwatch_collection(toad_write_path_t *path);
int toad_collection_replaced(const toad_write_path_t *path);
void toad_note_collection_write(toad_env_t *env, uintptr_t identity, const char *key, size_t index);

/* Read keys from the root outward. A non-null resumed key is moved into
 * the current step. Check returns -1 on failure, 0 to short-circuit or 1
 * to proceed with the RHS. The caller always releases the path. */
int eval_begin_write(const toad_node_t *node, toad_env_t *env, toad_write_path_t *path, toad_value_t *value);
void eval_select_receiver(toad_write_step_t *step, toad_value_t receiver);
int eval_read_write_key(toad_write_path_t *path, size_t i, toad_env_t *env,
                        toad_value_t *value, toad_value_t *resumed_key);
int eval_check_write(const toad_node_t *node, toad_env_t *env,
                     const toad_write_path_t *path, toad_value_t *old);
void eval_release_write(toad_write_path_t *path);
toad_value_t eval_commit_write(const toad_node_t *node, toad_env_t *env,
                               toad_write_path_t *path, toad_value_t *old);

/* The working node borrows immutable syntax. Its operand slots, optional
 * child pointer array and pending write belong to the suspended expression. */
typedef struct {
    toad_node_t marker;
    toad_value_t value;
} toad_saved_operand_t;

typedef struct {
    toad_node_t view;
    toad_node_t spread_value;
    toad_write_path_t *write;
    size_t key_index;
    const char *receiver_name;
    uint64_t receiver_revision;
    toad_node_t **items;
    size_t item_count;
    size_t count;
    size_t ready;
    size_t read;
    toad_saved_operand_t slots[];
} toad_generator_expression_t;

/* The parent owns the source snapshot and staged writes. On suspension
 * the next child evaluates only the missing default into the pending slot. */
typedef struct toad_pattern_cursor_s toad_pattern_cursor_t;
const toad_node_t *eval_resume_pattern(toad_pattern_cursor_t **cursor, const toad_node_t *node,
                                      toad_env_t *env, toad_value_t *slot);
void eval_release_pattern(toad_pattern_cursor_t *cursor, toad_env_t *env);

typedef struct {
    toad_coro_frame_t base;
    toad_env_t *active;
    toad_env_t *scope;
    toad_iterator_t iterator;
    toad_generator_expression_t *expression;
    toad_pattern_cursor_t *pattern;
    toad_value_t *destination; /* Borrowed from a parent until this frame pops. */
    toad_flow_t pending_flow;
    toad_value_t pending;
    int phase;
    unsigned loop_inputs;
    int error_line, error_column;
    char error_msg[256];
} toad_generator_frame_t;

int eval_generator_supports_yield(const toad_node_t *statement, const toad_node_t *site);
toad_value_t eval_generator_operand(toad_env_t *env, const toad_node_t *marker);
int eval_qualified_call(const toad_node_t *node, toad_env_t *env, char *name, size_t size);


int eval_generator_is_async(const toad_coroutine_t *generator);
struct toad_vm_coro_state_s *toad_generator_vm_coro(const toad_coroutine_t *generator);
const toad_type_t *toad_generator_contract(const toad_coroutine_t *generator);
void toad_generator_finish(toad_coroutine_t *generator);
int eval_await_handle(toad_value_t *value, toad_env_t *env);
toad_value_t toad_generator_create(toad_env_t *frame,
                                   toad_node_t *body, toad_env_t *definition,
                                   const toad_type_t *contract);
int eval_generator_advance(toad_value_t generator, toad_generator_action_t action,
                           toad_value_t input, toad_env_t *caller, toad_value_t *out);
int toad_env_track_generator(toad_coroutine_t *generator);
void toad_env_untrack_generator(toad_coroutine_t *generator);
size_t toad_generator_storage_bytes(const toad_coroutine_t *generator);
void toad_generator_discard(toad_coroutine_t *generator);
void toad_generator_retain(toad_coroutine_t *generator);
void toad_generator_release(toad_coroutine_t *generator);
toad_value_t eval_generator_method(mc_ctx_t *mc);

static inline int eval_is_jump(toad_flow_t flow) {
    return flow == toad_FLOW_BREAK || flow == toad_FLOW_CONTINUE;
}

/* A break/continue completion carries an integer distance in the same
 * slot that a return completion uses for its value. Count only loops and
 * switches. An unlabelled continue always passes through a switch. */
static inline toad_flow_t eval_consume_jump(toad_env_t *env, int is_loop) {
    toad_flow_t flow = env->flow;
    if (!eval_is_jump(flow)) return toad_FLOW_NORMAL;
    if (env->return_value.type == TOAD_VAL_INTEGER && env->return_value.data.integer > 0) {
        --env->return_value.data.integer;
        return toad_FLOW_NORMAL;
    }
    if (flow == toad_FLOW_CONTINUE && !is_loop) return toad_FLOW_NORMAL;
    env->return_value = (toad_value_t){.type = TOAD_VAL_NULL};
    env->flow = toad_FLOW_NORMAL;
    return flow;
}

#if defined(_MSC_VER)
#define TOAD_EVAL_NOINLINE __declspec(noinline)
#elif defined(__GNUC__)
#define TOAD_EVAL_NOINLINE __attribute__((noinline))
#else
#define TOAD_EVAL_NOINLINE
#endif

int eval_update_required(toad_update_t update, toad_value_t old);
toad_value_t eval_binary_values(const toad_node_t *node, toad_env_t *env, int op,
                                toad_value_t l_val, toad_value_t r_val);
toad_value_t eval_collection_node(const toad_node_t *node, toad_env_t *env);
toad_value_t eval_member_node(const toad_node_t *node, toad_env_t *env);
int eval_node_tick(toad_env_t *env);
int eval_loop_tick(toad_env_t *env);
enum { TOAD_GC_BATCH = 64 };
typedef struct {
    toad_env_t *root;
    uint64_t before, checked, threshold;
    unsigned remaining;
} toad_gc_window_t;
toad_gc_window_t toad_gc_begin(toad_env_t *env);
void toad_gc_collect_batch(toad_gc_window_t *window);
static inline void toad_gc_iteration(toad_gc_window_t *window) {
    if (window->root && !--window->remaining) toad_gc_collect_batch(window);
}
int eval_value_truthy(toad_value_t value);
toad_value_t toad_collection_size(size_t argc, toad_value_t *args, toad_env_t *env,
                                  mem_pool_t *arena);
int eval_strict_equal(toad_value_t lhs, toad_value_t rhs);
int append_template_value(tstr *result, toad_value_t value);
toad_value_t eval_promote_string(tstr text, const toad_node_t *node, toad_env_t *env);

toad_value_t eval_async_method(mc_ctx_t *mc);
toad_value_t toad_env_array_mutate(mc_ctx_t *mc, int push);
toad_value_t toad_env_delete_map_entry(mc_ctx_t *mc, const char *key);
toad_value_t eval_list_method(mc_ctx_t *mc);
toad_value_t eval_map_method(mc_ctx_t *mc);
toad_value_t eval_bytes_method(mc_ctx_t *mc);
toad_value_t eval_uuid_method(mc_ctx_t *mc);
toad_value_t eval_datetime_method(mc_ctx_t *mc);
int toad_datetime_member_get(toad_value_t value, const char *member, toad_value_t *out);
toad_value_t eval_date_method(mc_ctx_t *mc);
toad_value_t eval_time_method(mc_ctx_t *mc);
toad_value_t eval_duration_method(mc_ctx_t *mc);
toad_value_t eval_decimal_method(mc_ctx_t *mc);
int toad_date_member_get(toad_value_t value, const char *member, toad_value_t *out);
int toad_time_member_get(toad_value_t value, const char *member, toad_value_t *out);
int toad_duration_member_get(toad_value_t value, const char *member, toad_value_t *out);
int toad_decimal_member_get(toad_value_t value, const char *member, toad_value_t *out);
int toad_money_member_get(toad_value_t value, const char *member, toad_value_t *out);
int toad_enum_member_get(toad_value_t value, const char *member, toad_value_t *out);
toad_value_t eval_offset_datetime_method(mc_ctx_t *mc);
int toad_offset_datetime_member_get(toad_value_t value, const char *member,
                                      toad_value_t *out);
toad_value_t eval_typed_array_method(mc_ctx_t *mc);
int toad_typed_array_member_get(toad_value_t value, const char *member,
                                  toad_value_t *out);
toad_value_t toad_typed_array_get_value(toad_value_t value, size_t index);
/* The caller validates vector, typed array, list or set and the index.
 * The returned item borrows the source storage. */
static inline size_t toad_sequence_length(toad_value_t value) {
    if (value.type == TOAD_VAL_VECTOR) return value.data.vector.size;
    if (value.type == TOAD_VAL_TYPED_ARRAY) return value.data.typed_array.count;
    return value.data.list.count;
}

static inline toad_value_t toad_sequence_get(toad_value_t value, size_t index) {
    if (value.type == TOAD_VAL_VECTOR) return toad_val_num(value.data.vector.data[index]);
    if (value.type == TOAD_VAL_TYPED_ARRAY) return toad_typed_array_get_value(value, index);
    return toad_value_borrow(value.data.list.items[index]);
}

toad_value_t eval_string_method(mc_ctx_t *mc);
uint32_t toad_utf8_case_cp(uint32_t cp, int upper);
toad_value_t toad_utf8_map_case(mem_pool_t *arena, vstr text, int upper, int first_only);
int eval_value_text(toad_value_t value, char *buf, size_t buf_size,
                    const char **out_data, size_t *out_len);
toad_value_t eval_vector_method(mc_ctx_t *mc);

/* Built-in module accessors */
const toad_module_t *toad_module_math(void);
const toad_module_t *toad_module_string(void);
const toad_module_t *toad_module_stats(void);
const toad_module_t *toad_module_io(void);
const toad_module_t *toad_module_core(void);
const toad_module_t *toad_module_regex(void);

void toad_regex_ctx_destroy(void *ctx);

#endif /* TOAD_INTERNAL_H */
