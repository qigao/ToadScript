#ifndef TOAD_TC_INTERNAL_H
#define TOAD_TC_INTERNAL_H

#include "../internal.h"
#include <errno.h>
#include <math.h>
#include <stdarg.h>
#include <toad/detail/grammar_gen.h>

/* Inference lives only for a validation pass. Explicit contracts (including
 * expanded aliases) are stored in the syntax arena and copied with functions.
 * Unknown host expressions stay dynamic until their value crosses a contract. */
enum { TC_MAX_DEPTH = 96, TC_MAX_TYPES = 65536 };
static const unsigned TC_FIELD_ACCESS = (unsigned)TOAD_READONLY_FIELD | TOAD_WRITEONLY_FIELD;

typedef struct tc_relation_s {
  const toad_type_t *want, *got;
  const struct tc_relation_s *outer;
} tc_relation_t;

typedef struct {
  toad_type_t *arguments;
  toad_type_t *shape;
  unsigned structural_depth;
  int ready;
} tc_activation_t;

typedef struct tc_symbol_s {
  const char *name;
  toad_type_t *type;
  toad_node_t *definition;
  struct tc_generic_s *receiver;
  struct tc_symbol_s **pending_scope;
  struct tc_symbol_s *declaration_scope;
  int is_type;
  tc_activation_t *activation;
  /* Only flow refinements point back to a declaration. Reads use type,
   * writes must remain valid for the original binding. */
  struct tc_symbol_s *binding;
  int written;
  struct tc_symbol_s *next;
} tc_symbol_t;

typedef struct {
  mem_pool_t *pool;
  mem_pool_t *syntax;
  toad_env_t *env;
  tc_symbol_t *symbols;
  toad_type_t *returns;
  const toad_type_t *constant_result;
  toad_node_t *owner;
  int async_body;
  int getter_body;
  toad_type_t *generator;
  char *error;
  size_t error_size;
  unsigned resolving;
  unsigned checking_alias;
  int has_erased_bindings;
  unsigned structural_depth;
  const toad_type_path_t *specializing;
  const tc_relation_t *inferring;
  unsigned conditional_arm;
  /* Non-null only while resolving the test of a conditional type. */
  toad_type_t **infer_names;
  size_t expanded;
  size_t persisted;
  int failed;
} tc_t;

enum { TYPE_PREVIEW_BYTES = 72, TYPE_PREVIEW_DEPTH = 6 };
typedef struct {
  char text[TYPE_PREVIEW_BYTES];
  size_t size;
} type_preview_t;

typedef enum { TC_NO_CASE, TC_UPPER, TC_LOWER, TC_CAPITALIZE, TC_UNCAPITALIZE } tc_case_t;

typedef enum {
  TC_PLAIN, TC_PARTIAL, TC_REQUIRED, TC_PICK, TC_OMIT, TC_RECORD,
  TC_KEYOF, TC_INDEX, TC_TYPEOF, TC_READONLY, TC_INTERSECTION, TC_CONDITIONAL, TC_MAPPED,
  TC_NON_NULLABLE, TC_EXTRACT, TC_EXCLUDE, TC_AWAITED, TC_PARAMETERS, TC_RETURN_TYPE,
  TC_TEMPLATE, TC_CASE
} tc_operator_t;

typedef struct {
  toad_type_t *first;
  toad_type_t *last;
} tc_variants_t;

typedef struct tc_generic_s {
  const char *name;
  toad_type_t *constraint;
  const toad_type_t *actual;
  int class_parameter;
  int preserve_tuple;
  int preserve_literal;
  int empty_candidate;
  struct tc_generic_s *next;
} tc_generic_t;

extern toad_type_t tc_prim_number;
extern toad_type_t tc_prim_integer;
extern toad_type_t tc_prim_boolean;
extern toad_type_t tc_prim_string;
extern toad_type_t tc_prim_null;
extern toad_type_t tc_prim_any;
extern toad_type_t tc_prim_void;
extern toad_type_t tc_prim_never;
extern toad_type_t tc_prim_unknown;

static inline int tc_revisits(const tc_relation_t *path, const toad_type_t *a,
                              const toad_type_t *b) {
  for (; path; path = path->outer)
    if (path->want == a && path->got == b) return 1;
  return 0;
}

static inline int named(const toad_type_t *type, const char *name) {
  return type && type->name && strcmp(type->name, name) == 0;
}

static inline int tc_ignores_result(const toad_type_t *type) {
  return named(type, "void") && !toad_is_assertion(type);
}

static inline toad_type_t *tc_signature_parameters(const toad_type_t *type) {
  return type && type->kind == TOAD_TYPE_CALLABLE && (type->qualifiers & TOAD_GENERIC_CALLABLE) &&
         type->result ? type->result->next : NULL;
}

static inline int numeric(const toad_type_t *type) {
  if (type && type->kind == TOAD_TYPE_UNION) {
    for (const toad_type_t *p = type->children; p; p = p->next)
      if (!numeric(p)) return 0;
    return type->children != NULL;
  }
  return named(type, "number") || named(type, "float") || named(type, "int64") ||
         named(type, "int") || named(type, "integer");
}

static inline const char *describe_type(const toad_type_t *type) {
  return type && type->name ? type->name : "dynamic";
}

/* Cross-TU internal prototypes */
int tc_assignable(const toad_type_t *want, const toad_type_t *got);
int tc_assignable_in(const toad_type_t *want, const toad_type_t *got, const toad_type_t *required, const toad_type_t *received);
int tc_matching_arguments(const tc_relation_t *path, const toad_type_t *left, const toad_type_t *right, const toad_type_t *required, const toad_type_t *received);
void tc_preview_add(type_preview_t *out, const char *text);
void tc_preview_type(type_preview_t *out, const toad_type_t *type, unsigned depth);
int tc_primitive_name(const char *name);
int tc_same_literal(const toad_type_t *a, const toad_type_t *b);
toad_type_t *tc_annotation(tc_t *ctx, toad_node_t *site);
toad_type_t *tc_apply_resolved(tc_t *ctx, const toad_node_t *site, const toad_type_t *src, tc_operator_t op, toad_type_t *source, toad_type_t *other);
const toad_type_t *tc_as_base(tc_t *ctx, const toad_node_t *site, const toad_type_t *value, const char *name);
toad_type_t *tc_base(tc_t *ctx, const toad_node_t *site, const toad_node_t *def, const toad_type_t *object, unsigned depth);
tc_symbol_t *tc_bind(tc_t *ctx, const char *name, toad_type_t *type, toad_node_t *definition, int is_type);
tc_generic_t *tc_bind_class_args(tc_t *ctx, const toad_node_t *definition, const toad_type_t *actuals);
toad_type_t *tc_call(tc_t *ctx, toad_node_t *node, toad_type_t *signature, toad_node_t *definition, toad_node_t **args, size_t count);
toad_type_t *tc_call_bound(tc_t *ctx, toad_node_t *node, toad_type_t *signature, toad_node_t *definition, toad_node_t **args, size_t count, tc_generic_t *receiver);
int tc_call_target(tc_t *ctx, const toad_type_t *value);
tc_case_t tc_case_kind(const toad_type_t *type);
toad_type_t *tc_check_call(tc_t *ctx, toad_node_t *node, toad_type_t *signature, toad_node_t *definition, toad_node_t **args, size_t count, tc_generic_t *receiver, toad_type_t *const *hints);
void tc_check_properties(tc_t *ctx, toad_node_t *owner);
toad_node_t *tc_class(tc_t *ctx, const char *name);
toad_type_t *tc_class_arguments(tc_t *ctx, const toad_node_t *site, const toad_node_t *def, toad_type_t *actuals);
int tc_compare_generics(const toad_type_t *want, const toad_type_t *got, const toad_type_t *required, const toad_type_t *received);
int tc_compare_projections(const toad_type_t *want, const toad_type_t *got, const toad_type_t *required, const toad_type_t *received);
toad_type_t *tc_contextual(tc_t *ctx, toad_node_t *expr, toad_type_t *expected);
int tc_dependent(const toad_type_t *type);
const toad_type_t *tc_bind_dependent_view(const toad_type_t *type, toad_env_t *env,
                                          toad_type_t *view);
int tc_either_branch(const toad_type_t *value, const toad_type_t *test);
int tc_erased_binding(tc_t *ctx, const toad_node_t *site, const tc_symbol_t *symbol);
void tc_error(tc_t *ctx, const toad_node_t *node, const char *fmt, ...);
int tc_expand(tc_t *ctx, const toad_node_t *site, unsigned depth);
toad_type_t *tc_field(const toad_type_t *type, const char *name);
toad_type_t *tc_filter(tc_t *ctx, toad_type_t *type, const char *key, const toad_type_t *literal, const char *kind, int selected);
tc_symbol_t *tc_find(tc_t *ctx, const char *name, int is_type);
void tc_flow(tc_t *ctx, tc_symbol_t *sym, toad_type_t *type, int write);
toad_type_t *tc_function(tc_t *ctx, toad_node_t *fn, int body_pass);
toad_type_t *tc_function_body(tc_t *ctx, toad_node_t *fn, int body_pass, toad_type_t *const *hints, size_t hint_count);
int tc_generator_type(const toad_type_t *type);
tc_generic_t *tc_generic(tc_generic_t *bindings, const toad_type_t *param);
int tc_generic_compatible(tc_t *ctx, const toad_type_t *want, const toad_type_t *got, const toad_type_t *required, const toad_type_t *received);
toad_type_t *tc_generic_signature(tc_t *ctx, toad_type_t *type, toad_type_t *parameters);
int tc_has_class_signatures(const toad_node_t *def);
const toad_type_t *tc_index_item(const toad_type_t *source, const toad_type_t *key);
toad_type_t *tc_inferred_type(tc_t *ctx, const toad_node_t *site, toad_type_t *name, const toad_type_t *captures, int open);
void tc_inherit(tc_t *ctx, const toad_node_t *definition, toad_type_t *derived);
toad_type_t *tc_interface(tc_t *ctx, toad_node_t *node);
toad_type_t *tc_item(tc_t *ctx, const toad_type_t *src, const char *key);
toad_type_t *tc_literal(tc_t *ctx, const toad_node_t *node);
toad_type_t *tc_mapped(tc_t *ctx, const toad_node_t *site, const toad_type_t *param, tc_generic_t *bindings);
int tc_match_pattern(tc_t *ctx, const toad_node_t *site, const toad_type_t *test, const toad_type_t *value, toad_type_t **captures, unsigned depth);
int tc_match_text(const toad_type_t *type, vstr text, tc_t *ctx, const toad_node_t *site, toad_type_t **captures, unsigned depth);
int tc_matches_case(tc_case_t op, vstr text);
void tc_merge_flow(tc_t *ctx, tc_symbol_t *base, tc_symbol_t *a, tc_symbol_t *b);
toad_type_t *tc_mutable(tc_t *ctx, toad_type_t *value);
void tc_narrow(tc_t *ctx, const toad_node_t *condition, int selected);
toad_type_t *tc_new(tc_t *ctx, toad_type_kind_t kind, const char *name);
void tc_open_parameters(tc_t *ctx, toad_node_t *site);
tc_operator_t tc_operator(const toad_type_t *type);
void tc_parameters(tc_t *ctx, toad_node_t *site, toad_type_t *params, int prepare, int class_parameters);
void tc_pattern_bind(tc_t *ctx, toad_node_t *node, toad_type_t *type, int declaration, int contract);
toad_type_t *tc_pending_condition(tc_t *ctx, toad_type_t *value, toad_type_t *test, toad_type_t *yes, toad_type_t *no, toad_type_t *names, int distribute);
toad_type_t *tc_persist(tc_t *ctx, const toad_node_t *site, const toad_type_t *type);
void tc_predicate_parts(tc_t *ctx, const toad_node_t *site, tc_variants_t *out, const toad_type_t *type, const toad_type_t *claim, int selected);
tc_symbol_t *tc_prepare_named(tc_t *ctx, tc_symbol_t *symbol);
toad_type_t *tc_promise(tc_t *ctx, toad_type_t *value);
void tc_refine(tc_t *ctx, const toad_node_t *left, const toad_type_t *literal, int selected);
toad_type_t *tc_reflect_binding(tc_t *ctx, const toad_node_t *site, tc_symbol_t *binding);
void tc_require(tc_t *ctx, const toad_node_t *node, const toad_type_t *want, const toad_type_t *got, const char *where);
void tc_require_type_argument(tc_t *ctx, const toad_node_t *site, toad_type_t *bound, toad_type_t *actual, const char *name);
toad_type_t *tc_resolve(tc_t *ctx, const toad_node_t *site, const toad_type_t *src);
toad_type_t *tc_resolve_items(tc_t *ctx, const toad_node_t *site, const toad_type_t *src);
toad_type_t *tc_resolve_projection(tc_t *ctx, const toad_node_t *site, const char *name, toad_type_t *source, toad_type_t *key);
toad_type_t *tc_restore_member(tc_t *ctx, const toad_node_t *receiver, toad_type_t *visible, const char *key);
toad_type_t *tc_sequence_element(tc_t *ctx, toad_type_t *sequence);
int tc_shadow_erased(void *context, const char *name);
toad_type_t *tc_shape(tc_t *ctx, toad_type_t *type);
toad_type_t *tc_signature(tc_t *ctx, toad_node_t *const *args, size_t count, toad_type_t *returns);
toad_type_t *tc_specialize(tc_t *ctx, const toad_node_t *site, tc_generic_t *bindings, toad_type_t *pattern);
toad_type_t *tc_spread_element(tc_t *ctx, toad_node_t *site, toad_type_t *sequence);
toad_type_t *tc_template(tc_t *ctx, const toad_node_t *site, toad_type_t *parts);
toad_type_t *tc_text(tc_t *ctx, const toad_node_t *site, vstr a, vstr b, vstr c);
toad_type_t *tc_union(tc_t *ctx, toad_type_t *a, toad_type_t *b);
void tc_validate_guard(tc_t *ctx, const toad_node_t *site, const toad_type_t *result, const toad_type_t *params);
void tc_variant(tc_t *ctx, const toad_node_t *site, tc_variants_t *out, const toad_type_t *type);
toad_type_t *tc_variants(tc_t *ctx, tc_variants_t *out);
toad_type_t *tc_walk(tc_t *ctx, toad_node_t *node);
toad_type_t *tc_write_type(tc_symbol_t *sym);
void tc_written(tc_t *ctx, tc_symbol_t *sym, toad_type_t *value);
int tc_terminates(const toad_node_t *node);
const toad_type_t *tc_type_argument(const toad_type_t *param, const toad_type_t *args);
toad_type_t *tc_widen_scalar(toad_type_t *type);

#endif /* TOAD_TC_INTERNAL_H */
