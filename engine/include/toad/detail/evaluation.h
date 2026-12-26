#ifndef TOAD_DETAIL_EVALUATION_H
#define TOAD_DETAIL_EVALUATION_H

#include <toad/types.h>
#include <toad/detail/grammar_gen.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

/* A guarded recursive occurrence owns its field key, optional flag and
 * type arguments. Its result points to a closed shape in the same arena.
 * Traversals that copy or serialize the graph remap ancestor links. */
enum { TOAD_RECURSIVE_REFERENCE = 8192 };

static inline int toad_type_reference(const toad_type_t *type) {
    return type && type->kind == TOAD_TYPE_NAME && (type->qualifiers & TOAD_RECURSIVE_REFERENCE);
}

static inline const toad_type_t *toad_type_shape(const toad_type_t *type) {
    return toad_type_reference(type) ? type->result : type;
}

typedef struct toad_type_path_s {
    const toad_type_t *source;
    toad_type_t *copy;
    const struct toad_type_path_s *outer;
} toad_type_path_t;

static inline const toad_type_path_t *toad_type_parent(const toad_type_path_t *path,
                                                        const toad_type_t *target) {
    for (; path; path = path->outer) if (path->source == target) return path;
    return NULL;
}

/* The parser lowers async functions to a single internal submission. */
static inline int toad_async_wrapper(const toad_node_t *body) {
  if (!body || body->type != TOAD_NODE_BLOCK || body->data.block.count != 1) return 0;
  const toad_node_t *ret = body->data.block.statements[0];
  if (!ret || ret->type != TOAD_NODE_FLOW || ret->data.flow.type != toad_TOKEN_RETURN)
    return 0;
  const toad_node_t *call = ret->data.flow.value;
  return call && call->type == TOAD_NODE_FUNCTION_CALL && call->data.function.name &&
         strcmp(call->data.function.name, TOAD_ASYNC_SUBMIT_NAME) == 0;
}

static inline int toad_conditional_update(toad_update_t update) {
    return update == TOAD_UPDATE_NULLISH || update == TOAD_UPDATE_AND || update == TOAD_UPDATE_OR;
}

/* Account for the root and its snapshot chain in one identity walk.
 * The caller holds the execution lock. SIZE_MAX means accounting failed. */
size_t toad_context_retained_bytes(const toad_env_t *root);

/* Return nonzero on commit. Borrowed host buffers are copied only after the
 * binding accepts the value. Same-arena owned inputs may transfer on success. */
int toad_env_assign(toad_env_t *env, const char *name, toad_value_t value);

/* Check an owned or borrowed input without consuming it. */
int toad_check_value(const toad_type_t *type, toad_value_t value, toad_env_t *env,
                     const toad_node_t *site, const char *where);

/* Evaluate an admitted capture-free scalar lambda using a private per-call
 * frame. The caller supplies one double per named parameter. A failed call
 * leaves out unchanged and preserves the parent's flow or abort state. */
int toad_eval_scalar_lambda(toad_env_t *parent, const toad_node_t *lambda, const double *args,
                            size_t count, double *out);

/* The task borrows the Promise constructor or chain site during admission.
 * On success, out is NULL for an untyped call or owned by the task arena. */
int toad_capture_promise_site(toad_env_t *caller, toad_env_t *task, toad_node_t **out);

/* Borrow the callable, arguments and site until return. A nonzero result
 * indicates dispatch. Evaluation errors are propagated through env. */
int eval_callable_value(toad_value_t callee, const char *name, size_t argc,
                        toad_value_t *args, toad_env_t *env, const toad_node_t *site, toad_value_t *out);

/* Borrowed script function. Retain across any executor call or suspension. */
toad_value_t toad_promise_settler(toad_env_t *env, int64_t ticket, int reject);

/* The scheduler owns the request and serializes it with prior resumes.
 * The engine borrows both inputs and returns an owned iterator result. */
typedef enum { TOAD_GEN_NEXT, TOAD_GEN_RETURN, TOAD_GEN_THROW } toad_generator_action_t;
typedef enum {
    TOAD_STEP_ERROR = -1,
    TOAD_STEP_DONE = 0,
    TOAD_STEP_YIELDED = 1,
    TOAD_STEP_AWAITING = 2
} toad_coro_step_status_t;
toad_value_t toad_generator_result(toad_coroutine_t *generator, toad_generator_action_t action,
                                   toad_value_t input, toad_env_t *env);
toad_value_t toad_async_coro_create(toad_value_t fn, toad_env_t *caller_env);
void toad_generator_set_stackless_await(toad_coroutine_t *generator, int enabled);
toad_coro_step_status_t toad_coro_step(toad_coroutine_t *generator, toad_generator_action_t action,
                                       toad_value_t input, toad_env_t *caller, toad_value_t *out);

/* Reset a clean child environment for in-place slot reuse, preserving its
 * var table and small arena slab (<= 16 KiB). Returns 1 if reused, 0 if freed. */
int toad_env_try_reset_child(toad_env_t *env, toad_env_t *parent);

/* Fast-path constructor for generator iterator result objects `{value, done}`. */
toad_value_t toad_val_iter_result(toad_value_t value, int done);

/* Shared engine/script implementation boundary. The initializer has already
 * executed. Consume its ownership exactly as an ordinary AST assignment does.
 * Errors are reported through env->flow or env->aborted. */
toad_value_t eval_store_assignment(const toad_node_t *node, toad_env_t *env, toad_value_t value);

#ifdef __cplusplus
}
#endif
#endif
