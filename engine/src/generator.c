#include "internal.h"
#include <toad/detail/grammar_gen.h>
#include <limits.h>

/* The interpreter owns only AST continuations, never a saved native stack.
 * Frame storage grows with syntactic nesting, independently of the number
 * of yielded elements. A live function definition owns all syntax pointers. */
static const toad_value_t empty = {.type = TOAD_VAL_NULL};

/* A loop body, assignment, binary operation and yield can share the
 * same four allocations on the next iteration. Keep only cleared storage
 * and never retain variable-size argument arrays or suspended writes. */
enum { SPARE_FRAMES = 4, SPARE_OPERANDS = 2, YIELD_CACHE_SIZE = 16 };
typedef struct {
    const toad_node_t *node;
    uint8_t value_mode;
    uint8_t result;
} yield_cache_entry_t;

typedef struct {
    toad_coroutine_t header;
    int is_async;
    uint8_t is_async_fn;
    uint8_t stackless_await;
    uint8_t awaiting_resume;
    struct toad_vm_coro_state_s *vm_coro;
    const toad_type_t *contract; /* Bound in the suspended frame. */
    mem_buffer_t *syntax_storage; /* Retained AST buffer for standalone async coroutines. */
    size_t count;
    toad_generator_frame_t *frames[SPARE_FRAMES];
    toad_generator_expression_t *expressions[SPARE_OPERANDS];
    yield_cache_entry_t yield_cache[YIELD_CACHE_SIZE];
} generator_t;

static inline int is_async_handle(toad_value_t value) {
    return value.type == TOAD_VAL_ENUM &&
           vstr_eq(toad_enum_type_name(value), vstr_from_cstr(TOAD_ASYNC_HANDLE_TYPE));
}

static inline int is_awaitable_handle(toad_value_t value) {
    return value.type == TOAD_VAL_ENUM &&
           (vstr_eq(toad_enum_type_name(value), vstr_from_cstr(TOAD_ASYNC_HANDLE_TYPE)) ||
            vstr_eq(toad_enum_type_name(value), vstr_from_cstr("WorkerHandle")));
}

static inline int is_await_call(const toad_node_t *node) {
    return node && node->type == TOAD_NODE_FUNCTION_CALL &&
           node->data.function.name &&
           strcmp(node->data.function.name, "await") == 0 &&
           node->data.function.arg_count == 1;
}

static inline const toad_node_t *eval_suspend_site(const toad_node_t *statement, int allow_await,
                                                   int allow_yield) {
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
    if (!value) return NULL;
    if (allow_yield && value->type == TOAD_NODE_YIELD) return value;
    if (allow_await && is_await_call(value)) return value;
    return NULL;
}

static toad_value_t async_request(toad_value_t generator, toad_generator_action_t action,
                                  toad_value_t input, toad_env_t *env);

static inline int gen_is_inline_scalar(toad_value_type_t type) {
    return type == TOAD_VAL_NUMBER || type == TOAD_VAL_INTEGER ||
           type == TOAD_VAL_BOOL || type == TOAD_VAL_NULL;
}

static inline toad_value_t gen_clone_value(toad_value_t value, toad_env_t *env) {
    if (gen_is_inline_scalar(value.type)) {
        value.storage = NULL;
        value.ownership = TOAD_VALUE_OWNED;
        return value;
    }
    return toad_value_clone_to_env(value, env);
}

int eval_generator_is_async(const toad_coroutine_t *g) {
    return g && ((const generator_t *)g)->is_async;
}

struct toad_vm_coro_state_s *toad_generator_vm_coro(const toad_coroutine_t *g) {
    return g ? ((const generator_t *)g)->vm_coro : NULL;
}

const toad_type_t *toad_generator_contract(const toad_coroutine_t *g) {
    return g ? ((const generator_t *)g)->contract : NULL;
}

/* Await only script handles. A return must settle before leaving its try
 * block so rejection can enter the associated catch or finally clause. */
int eval_await_handle(toad_value_t *value, toad_env_t *env) {
    if (env->aborted || (env->flow != toad_FLOW_NORMAL && env->flow != toad_FLOW_RETURN)) return 0;
    if (value->type != TOAD_VAL_ENUM ||
        !vstr_eq(toad_enum_type_name(*value), vstr_from_cstr(TOAD_ASYNC_HANDLE_TYPE))) return 1;
    toad_flow_t pending = env->flow;
    toad_value_t handle = *value;
    *value = empty;
    env->flow = toad_FLOW_NORMAL;
    toad_value_t result = toad_call_internal("await", 1, &handle, env);
    toad_value_destroy(&handle);
    if (env->aborted || env->flow != toad_FLOW_NORMAL) {
        toad_value_destroy(&result);
        return 0;
    }
    *value = result;
    env->flow = pending;
    return 1;
}

static size_t expression_bytes(size_t count) {
    return sizeof(toad_generator_expression_t) + count * sizeof(toad_saved_operand_t);
}

size_t toad_generator_storage_bytes(const toad_coroutine_t *g) {
    const generator_t *state = (const generator_t *)g;
    size_t bytes = sizeof(*state) + state->count * sizeof(toad_generator_frame_t);
    for (size_t i = 0; i < SPARE_OPERANDS; ++i)
        if (state->expressions[i]) bytes += expression_bytes(i + 1);
    if (state->vm_coro) bytes += toad_vm_coro_bytes(state->vm_coro);
    return bytes;
}

static toad_generator_frame_t *top(toad_coroutine_t *g) {
    return (toad_generator_frame_t *)g->frames;
}

static int push_frame(toad_coroutine_t *g, const toad_node_t *node, toad_env_t *env) {
    if (!node || env->aborted || env->flow != toad_FLOW_NORMAL) return 0;
    generator_t *state = (generator_t *)g;
    toad_generator_frame_t *frame = state->count ? state->frames[--state->count]
                                                : malloc(sizeof(*frame));
    if (!frame) {
        env->aborted = 1;
        snprintf(env->error_msg, sizeof(env->error_msg), "Cannot allocate generator frame");
        return 0;
    }
    frame->base.node = (toad_node_t *)node;
    frame->base.next = g->frames;
    frame->base.block_index = 0;
    frame->active = env;
    frame->scope = NULL;
    frame->iterator.collection = empty;
    frame->iterator.exhausted = 1;
    frame->iterator.values = 0;
    frame->expression = NULL;
    frame->pattern = NULL;
    frame->destination = NULL;
    frame->pending_flow = toad_FLOW_NORMAL;
    frame->pending = empty;
    frame->phase = 0;
    frame->loop_inputs = 0;
    frame->error_line = 0;
    frame->error_column = 0;
    g->frames = &frame->base;
    return 1;
}

/* A statement owns the evaluation of its immediate expressions. Branch
 * bodies and nested functions have their own frames and are not operands.
 * The same ordering drives validation and the private, resumable AST view. */
typedef struct {
    toad_node_t **fixed[3];
    size_t count;
    toad_node_t ***items;
    size_t item_count;
    size_t stride;
} generator_inputs_t;

static generator_inputs_t inputs_of(toad_node_t *node, int value) {
    generator_inputs_t in = {.stride = 1};
    switch (node->type) {
        case TOAD_NODE_BINARY_OP:
            if (node->data.binary.left) in.fixed[in.count++] = &node->data.binary.left;
            in.fixed[in.count++] = &node->data.binary.right;
            break;
        case TOAD_NODE_IF:
            in.fixed[in.count++] = &node->data.if_stmt.condition;
            if (value) {
                in.fixed[in.count++] = &node->data.if_stmt.if_branch;
                in.fixed[in.count++] = &node->data.if_stmt.else_branch;
            }
            break;
        case TOAD_NODE_ASSIGNMENT:
        case TOAD_NODE_CONSTANT_DECL:
            in.fixed[in.count++] = &node->data.assignment.value;
            break;
        case TOAD_NODE_DESTRUCTURING_ASSIGNMENT:
            in.fixed[in.count++] = &node->data.destructuring.value;
            break;
        case TOAD_NODE_TYPE_ASSERTION:
            in.fixed[in.count++] = &node->data.type_assertion.expression;
            break;
        case TOAD_NODE_YIELD: in.fixed[in.count++] = &node->data.yield_expr.value; break;
        case TOAD_NODE_FLOW: in.fixed[in.count++] = &node->data.flow.value; break;
        case TOAD_NODE_THROW: in.fixed[in.count++] = &node->data.throw_stmt.value; break;
        case TOAD_NODE_SPREAD: in.fixed[in.count++] = &node->data.spread.child; break;
        case TOAD_NODE_SWITCH:
            in.fixed[in.count++] = &node->data.switch_stmt.value;
            in.items = &node->data.switch_stmt.cases;
            in.item_count = node->data.switch_stmt.case_count;
            in.stride = 2; /* Only case labels are operands. */
            break;
        case TOAD_NODE_FOR_IN: in.fixed[in.count++] = &node->data.for_in.collection; break;
        case TOAD_NODE_INSTANCEOF:
            in.fixed[in.count++] = &node->data.instanceof_expr.object;
            in.fixed[in.count++] = &node->data.instanceof_expr.class_expr;
            break;
        case TOAD_NODE_MEMBER_ACCESS:
            in.fixed[in.count++] = &node->data.member_access.object;
            break;
        case TOAD_NODE_MEMBER_SET:
            in.fixed[in.count++] = &node->data.member_set.value;
            break;
        case TOAD_NODE_INDEX_SET:
            /* Computed keys are evaluated by the write path in receiver order. */
            in.fixed[in.count++] = &node->data.index_access.value;
            break;
        case TOAD_NODE_INDEX:
            in.fixed[in.count++] = &node->data.index_access.array;
            in.fixed[in.count++] = &node->data.index_access.index;
            break;
        case TOAD_NODE_SLICE:
            in.fixed[in.count++] = &node->data.slice.array;
            in.fixed[in.count++] = &node->data.slice.start;
            in.fixed[in.count++] = &node->data.slice.end;
            break;
        case TOAD_NODE_INVOKE:
        case TOAD_NODE_FUNCTION_CALL:
            if (node->data.function.callee) in.fixed[in.count++] = &node->data.function.callee;
            in.items = &node->data.function.args;
            in.item_count = node->data.function.arg_count;
            break;
        case TOAD_NODE_MEMBER_CALL:
            in.fixed[in.count++] = &node->data.member_call.object;
            in.items = &node->data.member_call.args;
            in.item_count = node->data.member_call.arg_count;
            break;
        case TOAD_NODE_NEW:
            in.items = &node->data.new_expr.args;
            in.item_count = node->data.new_expr.arg_count;
            break;
        case TOAD_NODE_VECTOR:
            in.items = &node->data.vector.elements;
            in.item_count = node->data.vector.count;
            break;
        case TOAD_NODE_MAP_LITERAL:
            in.items = &node->data.map_literal.values;
            in.item_count = node->data.map_literal.count;
            break;
        case TOAD_NODE_TEMPLATE_STRING:
            in.items = &node->data.template_string.parts;
            in.item_count = node->data.template_string.part_count;
            break;
        case TOAD_NODE_BLOCK:
            /* An interpolation is represented as a block. A single
             * expression needs no additional lexical environment. */
            if (value && node->data.block.count == 1 && !node->data.block.has_lexical_declarations &&
                !node->data.block.has_named_functions) {
                in.items = &node->data.block.statements;
                in.item_count = 1;
            }
            break;
        default: break;
    }
    return in;
}

static toad_node_t **input_at(const generator_inputs_t *in, size_t index) {
    return index < in->count ? in->fixed[index] : &(*in->items)[(index - in->count) * in->stride];
}

static int contains_suspend(const toad_node_t *node, const toad_node_t *site, int value,
                            int allow_await, int allow_yield) {
    if (!node) return 0;
    switch (node->type) {
        case TOAD_NODE_NUMBER:
        case TOAD_NODE_INTEGER:
        case TOAD_NODE_VARIABLE:
        case TOAD_NODE_STRING:
        case TOAD_NODE_NULL:
        case TOAD_NODE_THIS: return 0;
        case TOAD_NODE_YIELD:
            if (allow_yield && (!site || node == site)) return 1;
            break;
        case TOAD_NODE_FUNCTION_CALL:
            if (allow_await && is_await_call(node) && (!site || node == site)) return 1;
            break;
        default: break;
    }
    if (node->type == TOAD_NODE_DESTRUCTURING_ASSIGNMENT &&
        contains_suspend(node->data.destructuring.targets, site, 1, allow_await, allow_yield))
        return 1;
    if (node->type == TOAD_NODE_INDEX_SET &&
        (contains_suspend(node->data.index_access.array, site, 1, allow_await, allow_yield) ||
         contains_suspend(node->data.index_access.index, site, 1, allow_await, allow_yield)))
        return 1;
    generator_inputs_t in = inputs_of((toad_node_t *)node, value);
    for (size_t i = 0; i < in.count + in.item_count; ++i)
        if (contains_suspend(*input_at(&in, i), site, 1, allow_await, allow_yield)) return 1;
    return 0;
}

static int contains_yield(const toad_node_t *node, const toad_node_t *site, int value) {
    return contains_suspend(node, site, value, 0, 1);
}

static int contains_yield_cached(generator_t *state, const toad_node_t *node, int value) {
    if (!node) return 0;
    int allow_await = state->stackless_await != 0;
    int allow_yield = !state->is_async_fn;
    switch (node->type) {
        case TOAD_NODE_NUMBER:
        case TOAD_NODE_INTEGER:
        case TOAD_NODE_VARIABLE:
        case TOAD_NODE_STRING:
        case TOAD_NODE_NULL:
        case TOAD_NODE_THIS: return 0;
        case TOAD_NODE_YIELD: return allow_yield;
        case TOAD_NODE_FUNCTION_CALL:
            if (allow_await && is_await_call(node)) return 1;
            break;
        default: break;
    }
    uint8_t mode_key = (uint8_t)((value ? 1u : 0u) | (allow_await ? 2u : 0u) | (allow_yield ? 4u : 0u));
    size_t slot = (((uintptr_t)node >> 4) ^ ((uintptr_t)mode_key * 7u)) & (YIELD_CACHE_SIZE - 1);
    yield_cache_entry_t *entry = &state->yield_cache[slot];
    if (entry->node == node && entry->value_mode == mode_key)
        return entry->result;
    int result = contains_suspend(node, NULL, value, allow_await, allow_yield);
    entry->node = node;
    entry->value_mode = mode_key;
    entry->result = (uint8_t)result;
    return result;
}

int eval_generator_supports_yield(const toad_node_t *statement, const toad_node_t *site) {
    switch (statement->type) {
        case TOAD_NODE_FOR:
            return contains_yield(statement->data.for_loop.init, site, 1) ||
                   contains_yield(statement->data.for_loop.condition, site, 1) ||
                   contains_yield(statement->data.for_loop.post, site, 1);
        case TOAD_NODE_WHILE:
            return contains_yield(statement->data.while_loop.condition, site, 1);
        case TOAD_NODE_DO_WHILE:
            return contains_yield(statement->data.do_while.condition, site, 1);
        default: return contains_yield(statement, site, 0);
    }
}

static void release_expression(generator_t *state, toad_generator_frame_t *frame) {
    toad_generator_expression_t *expr = frame->expression;
    if (!expr) return;
    for (size_t i = 0; i < expr->ready; ++i) {
        if (!gen_is_inline_scalar(expr->slots[i].value.type))
            toad_value_destroy(&expr->slots[i].value);
    }
    if (expr->write) {
        eval_release_write(expr->write);
        free(expr->write);
    }
    free(expr->items);
    size_t count = expr->count;
    if (state && count && count <= SPARE_OPERANDS && !state->expressions[count - 1]) {
        state->expressions[count - 1] = expr;
    } else free(expr);
    frame->expression = NULL;
}

/* Copy the parent and the child-pointer array, never the subtrees. Stop
 * after the last suspending operand. The evaluator handles the suffix. */
static int begin_expression(toad_coroutine_t *g, toad_generator_frame_t *frame) {
    if (!frame->destination && frame->base.node->type == TOAD_NODE_BLOCK) return 1;
    generator_t *state = (generator_t *)g;
    toad_node_t view = *frame->base.node;
    int value = frame->destination != NULL;
    generator_inputs_t in = inputs_of(&view, value);
    if (in.item_count > SIZE_MAX - in.count) goto failed;
    size_t count = in.count + in.item_count;
    while (count && !contains_yield_cached(state, *input_at(&in, count - 1), 1)) --count;
    if (!count && (view.type != TOAD_NODE_INDEX_SET ||
                   (!contains_yield_cached(state, view.data.index_access.array, 1) &&
                    !contains_yield_cached(state, view.data.index_access.index, 1)))) return 1;
    /* A named variable can be rebound while its arguments are suspended.
     * Select callable values at the same point as the ordinary evaluator. */
    toad_value_t callee = empty;
    int capture = 0;
    const char *name = (view.type == TOAD_NODE_FUNCTION_CALL &&
                        !(state->stackless_await && is_await_call(&view)))
                           ? view.data.function.name
                           : (view.type == TOAD_NODE_NEW ? view.data.new_expr.class_name : NULL);
    if (name) {
        int found = toad_env_lookup(frame->active, name, &callee);
        if (found < 0) {
            throw_error(frame->active, frame->base.node, "Cannot access '%s' before initialization", name);
            return 0;
        }
        if (view.type == TOAD_NODE_NEW && (!found || callee.type != TOAD_VAL_CLASS) &&
            (found || strcmp(name, "Promise") ||
             !toad_registered_function(frame->active, TOAD_ASYNC_PROMISE_NAME, 0))) {
            throw_error(frame->active, frame->base.node, "Undefined class '%s'", name);
            return 0;
        }
        capture = found && (callee.type == TOAD_VAL_FUNCTION || callee.type == TOAD_VAL_BOUND_METHOD ||
                            callee.type == TOAD_VAL_CLASS);
        if (capture) {
            if (count == SIZE_MAX) goto failed;
            ++count;
        }
    }
    if (count > (SIZE_MAX - sizeof(toad_generator_expression_t)) / sizeof(toad_saved_operand_t) ||
        in.item_count > SIZE_MAX / sizeof(toad_node_t *) / in.stride) goto failed;
    toad_generator_expression_t *expr = NULL;
    if (count && count <= SPARE_OPERANDS) {
        expr = state->expressions[count - 1];
        state->expressions[count - 1] = NULL;
    }
    if (!expr) expr = malloc(expression_bytes(count));
    if (!expr) goto failed;
    expr->write = NULL;
    expr->key_index = 0;
    expr->receiver_name = NULL;
    expr->receiver_revision = 0;
    expr->items = NULL;
    expr->item_count = 0;
    expr->count = count;
    expr->ready = 0;
    expr->read = 0;
    frame->expression = expr;
    if (in.item_count) {
        expr->item_count = in.item_count * in.stride;
        expr->items = malloc(expr->item_count * sizeof(*expr->items));
        if (!expr->items) goto failed;
        memcpy(expr->items, *in.items, expr->item_count * sizeof(*expr->items));
        *in.items = expr->items;
    }
    expr->view = view;
    const toad_node_t *receiver = view.type == TOAD_NODE_MEMBER_SET ? view.data.member_set.object : NULL;
    if (receiver && (receiver->type == TOAD_NODE_VARIABLE || receiver->type == TOAD_NODE_THIS)) {
        expr->receiver_name = receiver->type == TOAD_NODE_THIS ? "this" : receiver->data.variable.name;
        int status = toad_env_select_collection(frame->active, expr->receiver_name,
                                                &expr->receiver_revision);
        if (!status) {
            throw_error(frame->active, frame->base.node, "Unknown or uninitialized binding '%s'",
                        expr->receiver_name);
            return 0;
        }
        if ((status < 0 || toad_ambient_read(receiver)) && !toad_conditional_update(view.update) &&
            !toad_is_oop_value(toad_env_get(frame->active, expr->receiver_name).type)) {
            throw_error(frame->active, frame->base.node, "Cannot reassign constant '%s'",
                        expr->receiver_name);
            return 0;
        }
    }
    expr->spread_value = (toad_node_t){.type = TOAD_NODE_YIELD};
    if (capture) {
        expr->view.type = TOAD_NODE_INVOKE;
        if (view.type == TOAD_NODE_NEW) {
            expr->view.data.function.name = view.data.new_expr.class_name;
            expr->view.data.function.args = view.data.new_expr.args;
            expr->view.data.function.arg_count = view.data.new_expr.arg_count;
        }
        expr->slots[0].marker = (toad_node_t){.type = TOAD_NODE_YIELD};
        expr->slots[0].value = toad_value_retain(callee);
        expr->view.data.function.callee = &expr->slots[0].marker;
        expr->ready = 1;
    }
    return 1;
failed:
    release_expression(NULL, frame);
    frame->active->aborted = 1;
    snprintf(frame->active->error_msg, sizeof(frame->active->error_msg),
             "Cannot allocate generator operands");
    return 0;
}

static int skip_input(const toad_generator_expression_t *expr, size_t index) {
    if (!index) return 0;
    const toad_node_t *node = &expr->view;
    toad_value_t first = expr->slots[0].value;
    if (node->type == TOAD_NODE_INSTANCEOF) return first.type != TOAD_VAL_INSTANCE;
    if (node->type == TOAD_NODE_IF)
        return index != (eval_value_truthy(first) ? 1u : 2u);
    if (node->type == TOAD_NODE_BINARY_OP) {
        int op = node->data.binary.op;
        if (op == toad_TOKEN_NULLISH) return first.type != TOAD_VAL_NULL;
        if (op == toad_TOKEN_AND || op == toad_TOKEN_OR)
            return eval_value_truthy(first) == (op == toad_TOKEN_OR);
    }
    return node->optional_chain && first.type == TOAD_VAL_NULL &&
           (node->type == TOAD_NODE_INDEX || node->type == TOAD_NODE_SLICE ||
            node->type == TOAD_NODE_INVOKE || node->type == TOAD_NODE_MEMBER_CALL);
}

/* A callable property must be selected before its first argument. Retain
 * the selected function across suspension, even if a later write changes
 * the property. Ordinary methods still dispatch on the saved receiver. */
static int select_callee(toad_generator_expression_t *expr, toad_env_t *env) {
    toad_node_t *node = &expr->view;
    toad_value_t *receiver = &expr->slots[0].value;
    if (node->type == TOAD_NODE_MEMBER_CALL &&
        (receiver->type == TOAD_VAL_INSTANCE || receiver->type == TOAD_VAL_CLASS)) {
        toad_value_t callee;
        if (!toad_select_callable_member(*receiver, node->data.member_call.method,
                node->data.member_call.object->data.yield_expr.value, env, &callee))
            return !env->aborted && env->flow == toad_FLOW_NORMAL;
        toad_value_destroy(receiver);
        *receiver = callee;
        if (env->aborted || env->flow != toad_FLOW_NORMAL ||
            !eval_preserve_borrowed(receiver, env)) return 0;
        size_t count = node->data.member_call.arg_count;
        node->type = TOAD_NODE_INVOKE;
        node->data.function.name = NULL;
        node->data.function.callee = &expr->slots[0].marker;
        node->data.function.args = expr->items;
        node->data.function.arg_count = count;
    }
    if (node->type == TOAD_NODE_INVOKE && receiver->type != TOAD_VAL_FUNCTION &&
        receiver->type != TOAD_VAL_BOUND_METHOD && receiver->type != TOAD_VAL_CLASS &&
        (!node->optional_chain || receiver->type != TOAD_VAL_NULL)) {
        throw_error(env, node, "Value is not callable");
        return 0;
    }
    return 1;
}

static int same_receiver(toad_generator_expression_t *expr, toad_env_t *env) {
    if (!expr->receiver_name) return 1;
    uint64_t revision;
    if (toad_env_select_collection(env, expr->receiver_name, &revision) &&
        revision == expr->receiver_revision) return 1;
    throw_error(env, &expr->view, "Assignment receiver '%s' was replaced", expr->receiver_name);
    return 0;
}

/* Select keys one at a time. Between keys the cursor owns only snapshots,
 * names and identities. A resumed key forces a fresh lookup of the prefix. */
static int prepare_write(toad_coroutine_t *g, toad_generator_frame_t *frame) {
    toad_generator_expression_t *expr = frame->expression;
    toad_env_t *env = frame->active;
    toad_value_t current = empty;
    if (!expr->write) {
        expr->write = calloc(1, sizeof(*expr->write));
        if (!expr->write) {
            throw_error(env, &expr->view, "Cannot retain generator write");
            return -1;
        }
        if (!eval_begin_write(&expr->view, env, expr->write, &current)) return -1;
    } else {
        if (!eval_read_write_key(expr->write, expr->key_index, env, &current, &frame->pending))
            return -1;
        ++expr->key_index;
    }
    toad_write_path_t *path = expr->write;
    while (expr->key_index < path->count) {
        const toad_node_t *step = path->steps[expr->key_index].node;
        if (step->type != TOAD_NODE_MEMBER_ACCESS &&
            contains_yield_cached((generator_t *)g, step->data.index_access.index, 1)) {
            eval_select_receiver(&path->steps[expr->key_index], current);
            path->container = path->field_owner = empty;
            if (!push_frame(g, step->data.index_access.index, env)) return -1;
            top(g)->destination = &frame->pending;
            return 0;
        }
        if (!eval_read_write_key(path, expr->key_index, env, &current, NULL)) return -1;
        ++expr->key_index;
    }
    path->container = path->field_owner = empty;
    int selected = eval_check_write(&expr->view, env, path, &current);
    if (!selected && frame->destination) {
        *frame->destination = current;
        return -1;
    }
    if (selected > 0 && expr->view.data.index_access.op) {
        frame->pending = current;
        return eval_preserve_borrowed(&frame->pending, env) ? 1 : -1;
    }
    toad_value_destroy(&current);
    return selected > 0 ? 1 : -1;
}

/* Return 1 when ready, 0 after pushing an operand, -1 on abrupt completion.
 * The cursor advances before suspension. A child writes exactly one result
 * into the still-live parent, or propagates the abrupt completion. */
static int prepare_inputs(toad_coroutine_t *g, toad_generator_frame_t *frame) {
    toad_generator_expression_t *expr = frame->expression;
    toad_env_t *env = frame->active;
    if (expr->view.type == TOAD_NODE_INDEX_SET && !expr->ready) {
        int selected = prepare_write(g, frame);
        if (selected <= 0) return selected;
    }
    while (expr->ready < expr->count) {
        size_t i = expr->ready;
        if (i > 1 && expr->view.type == TOAD_NODE_SWITCH &&
            values_match(expr->slots[0].value, expr->slots[i - 1].value)) return 1;
        if (i && expr->slots[i - 1].marker.type == TOAD_NODE_SPREAD &&
            !eval_save_spread(&expr->slots[i - 1].value, &expr->slots[i - 1].marker, env)) return -1;
        if (i == 1 && !select_callee(expr, env)) return -1;
        generator_inputs_t in = inputs_of(&expr->view, frame->destination != NULL);
        toad_node_t **link = input_at(&in, i);
        toad_node_t *child = *link;
        toad_saved_operand_t *slot = &expr->slots[expr->ready++];
        slot->value = empty;
        if (!child || skip_input(expr, i)) {
            slot->marker.type = TOAD_NODE_NULL;
            continue;
        }
        if (!i && expr->view.type == TOAD_NODE_MEMBER_CALL) {
            char name[256];
            if (eval_qualified_call(&expr->view, env, name, sizeof(name))) {
                slot->marker.type = TOAD_NODE_NULL;
                continue;
            }
        }
        slot->marker = (toad_node_t){.type = TOAD_NODE_YIELD, .line = child->line,
                                    .column = child->column, .arena = child->arena};
        if (child->type == TOAD_NODE_SPREAD) {
            slot->marker.type = TOAD_NODE_SPREAD;
            slot->marker.data.spread.child = &expr->spread_value;
            child = child->data.spread.child;
        } else slot->marker.data.yield_expr.value = child;
        *link = &slot->marker;
        if (contains_yield_cached((generator_t *)g, child, 1)) {
            if (!push_frame(g, child, env)) return -1;
            top(g)->destination = &slot->value;
            return 0;
        }
        slot->value = toad_eval(child, env);
        if (env->aborted || env->flow != toad_FLOW_NORMAL ||
            (!gen_is_inline_scalar(slot->value.type) && !eval_preserve_borrowed(&slot->value, env)))
            return -1;
    }
    return 1;
}

static int enter_scope(toad_generator_frame_t *frame) {
    frame->scope = malloc(sizeof(*frame->scope));
    if (!frame->scope) {
        frame->active->aborted = 1;
        snprintf(frame->active->error_msg, sizeof(frame->active->error_msg),
                 "Cannot allocate generator scope");
        return 0;
    }
    eval_begin_scope(frame->scope, frame->active);
    frame->active = frame->scope;
    return !frame->scope->aborted;
}

static void leave_scope(toad_generator_frame_t *frame) {
    toad_env_t *scope = frame->scope;
    if (!scope) return;
    frame->active = scope->parent;
    toad_value_t pending = scope->flow == toad_FLOW_RETURN ? scope->return_value : empty;
    toad_value_t result = eval_end_scope(frame->active, scope, pending);
    if (frame->active->flow != toad_FLOW_RETURN) toad_value_destroy(&result);
    free(scope);
    frame->scope = NULL;
}

static void pop_frame(toad_coroutine_t *g, int discard) {
    generator_t *state = discard ? NULL : (generator_t *)g;
    toad_generator_frame_t *frame = top(g);
    if (state && state->is_async && !state->stackless_await &&
        frame->active->flow == toad_FLOW_RETURN)
        eval_await_handle(&frame->active->return_value, frame->active);
    release_expression(state, frame);
    if (frame->pattern) {
        /* IteratorClose may run user finally blocks and re-enter collection.
         * Detach the entire cursor before releasing any of its edges. */
        toad_pattern_cursor_t *pattern = frame->pattern;
        frame->pattern = NULL;
        eval_release_pattern(pattern, discard ? NULL : frame->active);
    }
    if (frame->iterator.collection.type != TOAD_VAL_NULL)
        eval_iterator_close(&frame->iterator, discard ? NULL : frame->active);
    if (discard && frame->scope) {
        toad_env_free(frame->scope);
        free(frame->scope);
    } else leave_scope(frame);
    if (!gen_is_inline_scalar(frame->pending.type))
        toad_value_destroy(&frame->pending);
    g->frames = frame->base.next;
    if (state && state->count < SPARE_FRAMES) {
        state->frames[state->count++] = frame;
    } else free(frame);
}

/* Both collection and explicit completion drain native storage without
 * executing script. The owner of the unlinked frame releases the frame
 * itself, after every cross-reference has been accounted for. */
void toad_generator_discard(toad_coroutine_t *g) {
    while (g->frames) pop_frame(g, 1);
    generator_t *state = (generator_t *)g;
    if (state->vm_coro) {
        toad_vm_coro_destroy(state->vm_coro);
        state->vm_coro = NULL;
    }
    while (state->count) free(state->frames[--state->count]);
    for (size_t i = 0; i < SPARE_OPERANDS; ++i) {
        free(state->expressions[i]);
        state->expressions[i] = NULL;
    }
    toad_value_destroy(&g->env->error_value);
    if (g->env->flow == toad_FLOW_RETURN) toad_value_destroy(&g->env->return_value);
    toad_env_release(g->env->parent);
    if (state->syntax_storage) {
        mem_buffer_release(state->syntax_storage);
        state->syntax_storage = NULL;
    }
    g->env = NULL;
    g->body = NULL;
    state->contract = NULL;
    g->state = TOAD_CORO_DONE;
    toad_generator_release(g);
}

static void finish_generator(toad_coroutine_t *g) {
    toad_env_t *env = g->env;
    toad_env_untrack_generator(g);
    toad_generator_discard(g);
    toad_env_free(env);
    free(env);
}

void toad_generator_finish(toad_coroutine_t *g) {
    if (g && g->state != TOAD_CORO_DONE) finish_generator(g);
}

toad_value_t toad_generator_create(toad_env_t *frame, toad_node_t *body, toad_env_t *definition,
                                   const toad_type_t *contract) {
    if (!definition || frame->parent != definition)
        return throw_error(frame, body, "Generator requires a retained function definition");
    if (body->data.block.is_async_body && !toad_registered_function(frame, TOAD_ASYNC_GENERATOR_NAME, 0))
        return throw_error(frame, body, "Async generator requires a task scheduler");
    generator_t *state = calloc(1, sizeof(*state));
    if (!state) return throw_error(frame, body, "Cannot allocate generator");
    state->is_async = body->data.block.is_async_body;
    state->contract = contract;
    toad_coroutine_t *g = &state->header;
    g->env = frame;
    g->body = body;
    g->ref_count = 1;
    g->state = TOAD_CORO_CREATED;
    if (body->type == TOAD_NODE_BLOCK && body->data.block.bytecode)
        state->vm_coro = toad_vm_coro_create(body->data.block.bytecode, frame);
    if (!state->vm_coro && !push_frame(g, body, frame)) {
        free(g);
        return empty;
    }
    if (!toad_env_track_generator(g)) {
        if (state->vm_coro) {
            toad_vm_coro_destroy(state->vm_coro);
            state->vm_coro = NULL;
        } else {
            pop_frame(g, 1);
        }
        free(g);
        return throw_error(frame, body, "Cannot track generator frame");
    }
    return (toad_value_t){.type = TOAD_VAL_COROUTINE, .ownership = TOAD_VALUE_OWNED,
                          .data.coroutine.coro = g};
}

void toad_generator_retain(toad_coroutine_t *g) {
    if (g) ++g->ref_count;
}

void toad_generator_release(toad_coroutine_t *g) {
    /* A suspended frame keeps one reference until it is unlinked. */
    if (g && --g->ref_count == 0) free(g);
}

static int tick(toad_env_t *env, const toad_node_t *node) {
    if (node->line > 0) {
        env->last_line = node->line;
        env->last_column = node->column;
    }
    return eval_node_tick(env);
}

static void discard_expression(const toad_node_t *node, toad_env_t *env) {
    if (!node) return;
    toad_value_t value = toad_eval(node, env);
    if (env->flow != toad_FLOW_RETURN) toad_value_destroy(&value);
}

static void save_completion(toad_generator_frame_t *frame) {
    toad_env_t *env = frame->active;
    frame->pending_flow = env->flow;
    if (env->flow == toad_FLOW_THROW) {
        frame->pending = env->error_value;
        env->error_value = empty;
        frame->error_line = env->error_line;
        frame->error_column = env->error_column;
        memcpy(frame->error_msg, env->error_msg, sizeof(frame->error_msg));
    } else if (env->flow == toad_FLOW_RETURN || eval_is_jump(env->flow)) {
        frame->pending = env->return_value;
        env->return_value = empty;
    }
    if (frame->pending.ownership == TOAD_VALUE_BORROWED)
        frame->pending = toad_value_clone_to_env(frame->pending, env);
    env->flow = toad_FLOW_NORMAL;
    env->error_line = env->error_column = 0;
    env->error_msg[0] = '\0';
}

static void restore_completion(toad_generator_frame_t *frame) {
    toad_env_t *env = frame->active;
    if (env->flow != toad_FLOW_NORMAL || env->aborted) return;
    env->flow = frame->pending_flow;
    if (env->flow == toad_FLOW_THROW) {
        env->error_value = frame->pending;
        env->error_line = frame->error_line;
        env->error_column = frame->error_column;
        memcpy(env->error_msg, frame->error_msg, sizeof(env->error_msg));
    } else if (env->flow == toad_FLOW_RETURN || eval_is_jump(env->flow))
        env->return_value = frame->pending;
    frame->pending = empty;
}

static void step_try(toad_coroutine_t *g, toad_generator_frame_t *frame, const toad_node_t *node) {
    if (!frame->phase) {
        frame->phase = 1;
        push_frame(g, node->data.try_catch.try_body, frame->active);
        return;
    }
    if (frame->phase == 1 && frame->active->flow == toad_FLOW_THROW &&
        node->data.try_catch.catch_body) {
        toad_env_t *env = frame->active;
        env->flow = toad_FLOW_NORMAL;
        if (!enter_scope(frame)) return;
        if (node->data.try_catch.catch_var)
            toad_env_set_local(frame->scope, node->data.try_catch.catch_var,
                               toad_value_borrow(env->error_value));
        toad_value_destroy(&env->error_value);
        env->error_line = env->error_column = 0;
        env->error_msg[0] = '\0';
        frame->phase = 2;
        push_frame(g, node->data.try_catch.catch_body, frame->active);
        return;
    }
    if (frame->phase == 2) leave_scope(frame);
    if (frame->phase == 3) restore_completion(frame);
    else if (node->data.try_catch.finally_body && !frame->active->aborted) {
        save_completion(frame);
        frame->phase = 3;
        push_frame(g, node->data.try_catch.finally_body, frame->active);
        return;
    }
    pop_frame(g, 0);
}

enum {
    LOOP_BODY = 1,
    LOOP_AFTER_INIT,
    LOOP_AFTER_UPDATE,
    LOOP_AFTER_TEST,
    LOOP_FOR_AWAIT_NEXT,
    LOOP_FOR_AWAIT_ITEM,
    LOOP_FOR_AWAIT_CLOSE
};
enum { SUSPEND_UPDATE = 1, SUSPEND_TEST = 2 };

static int loop_operand(toad_coroutine_t *g, toad_generator_frame_t *frame,
                        const toad_node_t *operand, int next_phase) {
    frame->phase = next_phase;
    if (!push_frame(g, operand, frame->active)) return 0;
    top(g)->destination = &frame->pending;
    return 1;
}

static int step_loop(toad_coroutine_t *g, toad_generator_frame_t *frame, const toad_node_t *node,
                     toad_generator_action_t *action_io, toad_value_t *input_io,
                     toad_env_t *caller, toad_value_t *out) {
    generator_t *state = (generator_t *)g;
    toad_env_t *env = frame->active;
    if (frame->phase == LOOP_FOR_AWAIT_CLOSE) {
        toad_generator_action_t act = *action_io;
        toad_value_t inp = *input_io;
        *action_io = TOAD_GEN_NEXT;
        *input_io = empty;
        frame->iterator.exhausted = 1;
        if (act == TOAD_GEN_THROW && frame->pending_flow != toad_FLOW_THROW) {
            if (!gen_is_inline_scalar(frame->pending.type)) toad_value_destroy(&frame->pending);
            frame->pending = empty;
            frame->pending_flow = toad_FLOW_NORMAL;
            env->flow = toad_FLOW_THROW;
            env->error_value = gen_clone_value(inp, env);
            env->error_line = node->line;
            env->error_column = node->column;
        } else {
            restore_completion(frame);
        }
        pop_frame(g, 0);
        return 0;
    }

    if (frame->phase != LOOP_FOR_AWAIT_NEXT && frame->phase != LOOP_FOR_AWAIT_ITEM &&
        env->flow != toad_FLOW_NORMAL && eval_consume_jump(env, 1) != toad_FLOW_CONTINUE) {
        goto close_and_pop;
    }

    const toad_node_t *body = NULL, *condition = NULL;
    if (node->type == TOAD_NODE_FOR_IN) {
        if (!frame->phase) {
            toad_value_t source = toad_eval(node->data.for_in.collection, env);
            if (!eval_iterator_init(&frame->iterator, source, node->data.for_in.of_values, node, env))
                goto close_and_pop;
            int decl = node->data.for_in.declaration;
            if (decl == toad_TOKEN_LET || decl == toad_TOKEN_CONST) {
                if (!enter_scope(frame)) goto close_and_pop;
                env = frame->active;
            }
        }
        if (state->stackless_await && node->data.for_in.of_values == TOAD_FOR_AWAIT) {
            toad_iterator_t *it = &frame->iterator;
            if (frame->phase == LOOP_FOR_AWAIT_NEXT) {
                toad_generator_action_t act = *action_io;
                toad_value_t inp = *input_io;
                *action_io = TOAD_GEN_NEXT;
                *input_io = empty;
                if (act == TOAD_GEN_THROW) {
                    it->exhausted = 1;
                    env->flow = toad_FLOW_THROW;
                    env->error_value = gen_clone_value(inp, env);
                    env->error_line = node->line;
                    env->error_column = node->column;
                    goto close_and_pop;
                }
                if (act == TOAD_GEN_RETURN) {
                    env->flow = toad_FLOW_RETURN;
                    env->return_value = gen_clone_value(inp, env);
                    goto close_and_pop;
                }
                const toad_value_t *done = toad_map_get_ptr(&inp, "done");
                const toad_value_t *val = toad_map_get_ptr(&inp, "value");
                if (!done || done->type != TOAD_VAL_BOOL || !val) {
                    it->exhausted = 1;
                    throw_error(env, node, "Invalid async generator result");
                    goto close_and_pop;
                }
                if (done->data.boolean) {
                    it->exhausted = 1;
                    goto close_and_pop;
                }
                int ready = eval_loop_tick(env) && eval_iteration_bind(node, env, *val);
                if (!ready) goto close_and_pop;
                body = node->data.for_in.body;
            } else if (frame->phase == LOOP_FOR_AWAIT_ITEM) {
                toad_generator_action_t act = *action_io;
                toad_value_t inp = *input_io;
                *action_io = TOAD_GEN_NEXT;
                *input_io = empty;
                if (act == TOAD_GEN_THROW) {
                    env->flow = toad_FLOW_THROW;
                    env->error_value = gen_clone_value(inp, env);
                    env->error_line = node->line;
                    env->error_column = node->column;
                    goto close_and_pop;
                }
                if (act == TOAD_GEN_RETURN) {
                    env->flow = toad_FLOW_RETURN;
                    env->return_value = gen_clone_value(inp, env);
                    goto close_and_pop;
                }
                int ready = eval_loop_tick(env) && eval_iteration_bind(node, env, inp);
                if (!ready) goto close_and_pop;
                body = node->data.for_in.body;
            } else if (it->collection.type == TOAD_VAL_COROUTINE &&
                       eval_generator_is_async(it->collection.data.coroutine.coro)) {
                toad_value_t req = async_request(it->collection, TOAD_GEN_NEXT, empty, env);
                if (env->aborted || env->flow != toad_FLOW_NORMAL) {
                    toad_value_destroy(&req);
                    goto close_and_pop;
                }
                frame->phase = LOOP_FOR_AWAIT_NEXT;
                *out = gen_clone_value(req, caller);
                toad_value_destroy(&req);
                if (caller->aborted) { env->aborted = 1; return 0; }
                return TOAD_STEP_AWAITING;
            } else {
                toad_value_t item;
                int rc = eval_iterator_next_raw(it, &item, env);
                if (rc <= 0) {
                    toad_value_destroy(&item);
                    goto close_and_pop;
                }
                if (is_awaitable_handle(item)) {
                    frame->phase = LOOP_FOR_AWAIT_ITEM;
                    *out = gen_clone_value(item, caller);
                    toad_value_destroy(&item);
                    if (caller->aborted) { env->aborted = 1; return 0; }
                    return TOAD_STEP_AWAITING;
                }
                int ready = eval_loop_tick(env) && eval_iteration_bind(node, env, item);
                toad_value_destroy(&item);
                if (!ready) goto close_and_pop;
                body = node->data.for_in.body;
            }
        } else {
            toad_value_t item;
            int ready = eval_iterator_next(&frame->iterator, &item, env) > 0 &&
                        eval_loop_tick(env) && eval_iteration_bind(node, env, item);
            toad_value_destroy(&item);
            if (!ready) goto close_and_pop;
            body = node->data.for_in.body;
        }
    } else {
        int first = !frame->phase;
        if (node->type == TOAD_NODE_FOR) {
            body = node->data.for_loop.body;
            condition = node->data.for_loop.condition;
            if (first && contains_yield_cached(state, node->data.for_loop.post, 1))
                frame->loop_inputs |= SUSPEND_UPDATE;
        } else if (node->type == TOAD_NODE_DO_WHILE) {
            body = node->data.do_while.body;
            condition = node->data.do_while.condition;
        } else {
            body = node->data.while_loop.body;
            condition = node->data.while_loop.condition;
        }
        if (first && contains_yield_cached(state, condition, 1)) frame->loop_inputs |= SUSPEND_TEST;
        if (node->type == TOAD_NODE_DO_WHILE && first) condition = NULL;

        /* init and post complete before the condition. A resumed test must
         * not advance a captured loop binding or run the post expression again. */
        if (node->type == TOAD_NODE_FOR && (first || frame->phase == LOOP_BODY)) {
            const toad_node_t *init = node->data.for_loop.init;
            const toad_node_t *step = first ? init : node->data.for_loop.post;
            if (first && eval_for_lexical(init)) {
                if (!enter_scope(frame)) goto close_and_pop;
                env = frame->active;
                if (!eval_for_bindings(init, env, 1)) goto close_and_pop;
            } else if (!first && frame->scope && !eval_for_bindings(init, env, 0)) goto close_and_pop;
            if (step && step->type == TOAD_NODE_BLOCK) {
                /* The child block owns the statement cursor. Resuming a later
                 * expression must not replay the earlier initializers. */
                frame->phase = first ? LOOP_AFTER_INIT : LOOP_AFTER_UPDATE;
                if (push_frame(g, step, env)) return 0;
                goto close_and_pop;
            }
            if (first ? contains_yield_cached(state, step, 1) : (frame->loop_inputs & SUSPEND_UPDATE)) {
                if (loop_operand(g, frame, step, first ? LOOP_AFTER_INIT : LOOP_AFTER_UPDATE)) return 0;
                goto close_and_pop;
            }
            discard_expression(step, env);
            if (env->aborted || env->flow != toad_FLOW_NORMAL) goto close_and_pop;
        }
        if (frame->phase == LOOP_AFTER_INIT || frame->phase == LOOP_AFTER_UPDATE)
            toad_value_destroy(&frame->pending);
        if (node->type == TOAD_NODE_FOR && frame->scope &&
            (first || frame->phase == LOOP_AFTER_INIT) &&
            !eval_for_bindings(node->data.for_loop.init, env, 0)) goto close_and_pop;
        if (frame->phase == LOOP_AFTER_TEST) {
            int keep = eval_value_truthy(frame->pending);
            toad_value_destroy(&frame->pending);
            if (!keep) goto close_and_pop;
        } else if (condition && (frame->loop_inputs & SUSPEND_TEST)) {
            if (loop_operand(g, frame, condition, LOOP_AFTER_TEST)) return 0;
            goto close_and_pop;
        } else if (condition && !eval_condition(condition, env)) goto close_and_pop;
        if (!eval_loop_tick(env)) goto close_and_pop;
    }
    frame->phase = LOOP_BODY;
    if (push_frame(g, body, env)) return 0;
close_and_pop:
    if (state->stackless_await && !env->aborted && !frame->iterator.exhausted &&
        frame->iterator.values && frame->iterator.collection.type == TOAD_VAL_COROUTINE &&
        eval_generator_is_async(frame->iterator.collection.data.coroutine.coro)) {
        save_completion(frame);
        toad_value_t req = async_request(frame->iterator.collection, TOAD_GEN_RETURN, empty, env);
        if (!env->aborted && env->flow == toad_FLOW_NORMAL && is_awaitable_handle(req)) {
            frame->phase = LOOP_FOR_AWAIT_CLOSE;
            *out = gen_clone_value(req, caller);
            toad_value_destroy(&req);
            if (caller->aborted) { env->aborted = 1; return 0; }
            return TOAD_STEP_AWAITING;
        }
        toad_value_destroy(&req);
        restore_completion(frame);
        frame->iterator.exhausted = 1;
    }
    pop_frame(g, 0);
    return 0;
}

static void complete_yield(toad_generator_frame_t *frame, toad_value_t value,
                           toad_generator_action_t action, toad_env_t *env) {
    const toad_node_t *node = frame->base.node;
    if (frame->destination && action == TOAD_GEN_NEXT) {
        *frame->destination = gen_clone_value(value, env);
    } else if (action == TOAD_GEN_RETURN || (action == TOAD_GEN_NEXT && node->type == TOAD_NODE_FLOW)) {
        env->flow = toad_FLOW_RETURN;
        env->return_value = gen_clone_value(value, env);
    } else if (action == TOAD_GEN_THROW || node->type == TOAD_NODE_THROW) {
        env->flow = toad_FLOW_THROW;
        env->error_value = gen_clone_value(value, env);
        env->error_line = node->line;
        env->error_column = node->column;
    } else if (node->type == TOAD_NODE_DESTRUCTURING_ASSIGNMENT) {
        toad_value_t stored = eval_store_pattern(node, env, toad_value_borrow(value));
        toad_value_destroy(&stored);
    } else if (node->type == TOAD_NODE_ASSIGNMENT || node->type == TOAD_NODE_CONSTANT_DECL) {
        toad_value_t stored = eval_store_assignment(node, env, toad_value_borrow(value));
        toad_value_destroy(&stored);
    }
}

static int step_await(toad_coroutine_t *g, toad_generator_frame_t *frame, const toad_node_t *site,
                      toad_generator_action_t action, toad_value_t input,
                      toad_env_t *caller, toad_value_t *out) {
    toad_env_t *env = frame->active;
    if (!frame->phase) {
        toad_value_t value = toad_eval(site->data.function.args[0], env);
        if (env->aborted || env->flow != toad_FLOW_NORMAL) {
            toad_value_destroy(&value);
            pop_frame(g, 0);
            return 0;
        }
        if (!is_awaitable_handle(value)) {
            complete_yield(frame, value, TOAD_GEN_NEXT, env);
            toad_value_destroy(&value);
            pop_frame(g, 0);
            return 0;
        }
        frame->phase = 1;
        *out = gen_clone_value(value, caller);
        toad_value_destroy(&value);
        if (caller->aborted) {
            env->aborted = 1;
            pop_frame(g, 0);
            return 0;
        }
        return TOAD_STEP_AWAITING;
    }
    complete_yield(frame, input, action, env);
    pop_frame(g, 0);
    return 0;
}

/* A delegated iterator receives subsequent input and abrupt completions.
 * The delegate's final return value completes the enclosing yield* expression. */
static int step_yield(toad_coroutine_t *g, toad_generator_frame_t *frame, const toad_node_t *site,
                      toad_generator_action_t action, toad_value_t input,
                      toad_env_t *caller, toad_value_t *out) {
    generator_t *state = (generator_t *)g;
    toad_env_t *env = frame->active;
    toad_value_t value = empty;
    if (frame->phase == 2) {
        /* Resumed after awaiting an AsyncHandle passed to `yield expr`. */
        if (action == TOAD_GEN_THROW) {
            complete_yield(frame, input, TOAD_GEN_THROW, env);
            goto done;
        }
        if (action == TOAD_GEN_RETURN) {
            complete_yield(frame, input, TOAD_GEN_RETURN, env);
            goto done;
        }
        frame->phase = 1;
        value = gen_clone_value(input, env);
        goto emit_yield;
    }
    if (frame->phase == 3) {
        /* Resumed after awaiting a delegated async generator step `{value, done}`. */
        toad_iterator_t *it = &frame->iterator;
        if (action == TOAD_GEN_THROW) {
            it->exhausted = 1;
            complete_yield(frame, input, TOAD_GEN_THROW, env);
            goto done;
        }
        if (action == TOAD_GEN_RETURN) {
            complete_yield(frame, input, TOAD_GEN_RETURN, env);
            goto done;
        }
        const toad_value_t *done = toad_map_get_ptr(&input, "done");
        const toad_value_t *val = toad_map_get_ptr(&input, "value");
        if (!done || done->type != TOAD_VAL_BOOL || !val) {
            it->exhausted = 1;
            throw_error(env, site, "Invalid async generator result");
            goto done;
        }
        if (!done->data.boolean) {
            frame->phase = 1;
            value = gen_clone_value(*val, env);
            goto emit_yield;
        }
        it->exhausted = 1;
        complete_yield(frame, *val, TOAD_GEN_NEXT, env);
        goto done;
    }
    if (!frame->phase) {
        if (site->data.yield_expr.value) value = toad_eval(site->data.yield_expr.value, env);
        if (env->aborted || env->flow != toad_FLOW_NORMAL) goto done;
        frame->phase = 1;
        if (!site->data.yield_expr.delegate) goto suspend;
        int mode = eval_generator_is_async(g) ? TOAD_FOR_AWAIT : 1;
        int ready = eval_iterator_init(&frame->iterator, value, mode, site, env);
        value = empty;
        if (!ready) goto done;
        action = TOAD_GEN_NEXT;
        input = empty;
    } else if (!site->data.yield_expr.delegate) {
        complete_yield(frame, input, action, env);
        goto done;
    }

    toad_iterator_t *it = &frame->iterator;
    if (it->collection.type == TOAD_VAL_COROUTINE) {
        if (state->stackless_await && eval_generator_is_async(it->collection.data.coroutine.coro)) {
            toad_value_t req = async_request(it->collection, action, input, env);
            if (env->aborted || env->flow != toad_FLOW_NORMAL) {
                toad_value_destroy(&req);
                goto done;
            }
            frame->phase = 3;
            *out = gen_clone_value(req, caller);
            toad_value_destroy(&req);
            if (caller->aborted) { env->aborted = 1; return 0; }
            return TOAD_STEP_AWAITING;
        }
        int rc = eval_generator_advance(it->collection, action, input, env, &value);
        it->exhausted = rc <= 0;
        if (rc < 0) goto done;
        if (rc > 0) goto suspend;
        if (eval_generator_is_async(g)) {
            if (state->stackless_await && is_async_handle(value)) {
                frame->phase = 2;
                /* Note: delegate finished with an AsyncHandle; await it before completing yield*. */
                *out = gen_clone_value(value, caller);
                toad_value_destroy(&value);
                if (caller->aborted) { env->aborted = 1; return 0; }
                return TOAD_STEP_AWAITING;
            }
            if (!state->stackless_await && !eval_await_handle(&value, env)) goto done;
        }
        if (action == TOAD_GEN_THROW) action = TOAD_GEN_NEXT;
    } else if (action != TOAD_GEN_NEXT) {
        complete_yield(frame, input, action, env);
        goto done;
    } else {
        int rc = state->stackless_await ? eval_iterator_next_raw(it, &value, env)
                                        : eval_iterator_next(it, &value, env);
        if (rc < 0) goto done;
        if (rc > 0) goto suspend;
    }
    complete_yield(frame, value, action, env);
done:
    toad_value_destroy(&value);
    pop_frame(g, 0);
    return 0;

suspend:
    if (eval_generator_is_async(g)) {
        if (state->stackless_await) {
            if (is_async_handle(value)) {
                frame->phase = 2;
                *out = gen_clone_value(value, caller);
                toad_value_destroy(&value);
                if (caller->aborted) { env->aborted = 1; return 0; }
                return TOAD_STEP_AWAITING;
            }
        } else if (!eval_await_handle(&value, env)) {
            goto done;
        }
    }
emit_yield:
    if (site->data.yield_expr.delegate && !eval_loop_tick(env)) goto done;
    const toad_type_t *type = ((generator_t *)g)->contract;
    if (type && type->children &&
        !toad_check_value(type->children, value, env, site, "Yield value")) goto done;
    *out = gen_clone_value(value, caller);
    if (!caller->aborted && type && !gen_is_inline_scalar(out->type) &&
        !toad_materialize_elements(type->children, out, caller))
        toad_value_destroy(out);
    if (!gen_is_inline_scalar(value.type)) toad_value_destroy(&value);
    if (caller->aborted) {
        env->aborted = 1;
        return 0;
    }
    return TOAD_STEP_YIELDED;
}

/* The RHS is evaluated once. Subsequent children are selected lazily by
 * the ordinary pattern walker so present fields never run a default. */
static void step_pattern(toad_coroutine_t *g, toad_generator_frame_t *frame) {
    const toad_node_t *node = frame->base.node;
    toad_env_t *env = frame->active;
    if (env->flow == toad_FLOW_NORMAL) {
        const toad_node_t *child;
        if (!frame->phase) {
            if (!tick(env, node)) return;
            child = node->data.destructuring.value;
            frame->phase = 1;
        } else {
            child = eval_resume_pattern(&frame->pattern, node, env, &frame->pending);
        }
        if (child && push_frame(g, child, env)) {
            top(g)->destination = &frame->pending;
            return;
        }
        if (!env->aborted && env->flow == toad_FLOW_NORMAL && frame->destination) {
            *frame->destination = frame->pending;
            frame->pending = empty;
        }
    }
    pop_frame(g, 0);
}

static int run_generator(toad_coroutine_t *g, toad_generator_action_t action, toad_value_t input,
                         toad_env_t *caller, toad_value_t *out) {
    generator_t *state = (generator_t *)g;
    int allow_await = state->stackless_await != 0;
    int allow_yield = !state->is_async_fn;
    toad_gc_window_t window = toad_gc_begin(g->env);
    while (g->frames) {
        toad_generator_frame_t *frame = top(g);
        toad_env_t *env = frame->active;
        const toad_node_t *node = frame->base.node;
        if (env->aborted) {
            pop_frame(g, 0);
            continue;
        }
        /* Resuming a stackless `return <AsyncHandle>` suspension. */
        if (node->type == TOAD_NODE_FLOW && frame->phase == 2) {
            if (action == TOAD_GEN_THROW) {
                env->flow = toad_FLOW_THROW;
                env->error_value = gen_clone_value(input, env);
                env->error_line = node->line;
                env->error_column = node->column;
            } else {
                env->flow = toad_FLOW_RETURN;
                env->return_value = gen_clone_value(input, env);
            }
            action = TOAD_GEN_NEXT;
            input = empty;
            pop_frame(g, 0);
            continue;
        }
        if (node->type == TOAD_NODE_DESTRUCTURING_ASSIGNMENT &&
            (frame->phase || contains_yield_cached(state, node->data.destructuring.targets, 1))) {
            step_pattern(g, frame);
            continue;
        }
        const toad_node_t *site = (frame->destination && node->type != TOAD_NODE_YIELD &&
                                   !(allow_await && is_await_call(node)))
                                    ? NULL : eval_suspend_site(node, allow_await, allow_yield);
        if (!frame->phase && !frame->expression) {
            if (!tick(env, node)) continue;
            const toad_node_t *site_arg = NULL;
            if (site) {
                site_arg = site->type == TOAD_NODE_YIELD ? site->data.yield_expr.value
                                                         : site->data.function.args[0];
            }
            int direct = site && !contains_yield_cached(state, site_arg, 1);
            if (!direct && !begin_expression(g, frame)) {
                pop_frame(g, 0);
                continue;
            }
            if ((direct || frame->expression) && node->type == TOAD_NODE_ASSIGNMENT &&
                toad_conditional_update(node->update)) {
                toad_value_t old;
                if (!eval_conditional_binding(node, env, &old)) {
                    if (frame->destination && !env->aborted && env->flow == toad_FLOW_NORMAL) {
                        *frame->destination = old;
                        eval_preserve_borrowed(frame->destination, env);
                    } else toad_value_destroy(&old);
                    pop_frame(g, 0);
                    continue;
                }
                if (frame->expression) frame->expression->view.update = TOAD_UPDATE_NONE;
            }
        }
        if (frame->expression) {
            if (!frame->phase) {
                int ready = env->flow == toad_FLOW_NORMAL ? prepare_inputs(g, frame) : -1;
                if (ready < 0) pop_frame(g, 0);
                if (ready <= 0) continue;
            }
            node = &frame->expression->view;
            if (frame->expression->write) {
                toad_value_t stored = eval_commit_write(node, env, frame->expression->write,
                                                        &frame->pending);
                if (frame->destination) *frame->destination = stored;
                else toad_value_destroy(&stored);
                pop_frame(g, 0);
                continue;
            }
            if (!same_receiver(frame->expression, env)) {
                pop_frame(g, 0);
                continue;
            }
            if (allow_yield && node->type == TOAD_NODE_YIELD) site = node;
            else if (allow_await && is_await_call(node)) site = node;
            else site = NULL;
        }
        if (site) {
            int st = site->type == TOAD_NODE_YIELD
                         ? step_yield(g, frame, site, action, input, caller, out)
                         : step_await(g, frame, site, action, input, caller, out);
            if (st) return st;
            action = TOAD_GEN_NEXT;
            input = empty;
            continue;
        }
        if (frame->destination) {
            *frame->destination = toad_eval(node, env);
            if (!env->aborted && env->flow == toad_FLOW_NORMAL &&
                !gen_is_inline_scalar(frame->destination->type))
                eval_preserve_borrowed(frame->destination, env);
            pop_frame(g, 0);
            continue;
        }
        switch (node->type) {
            case TOAD_NODE_BLOCK:
                if (!frame->phase) {
                    if ((node->data.block.has_lexical_declarations ||
                         node->data.block.has_named_functions) && !enter_scope(frame)) break;
                    env = frame->active;
                    frame->phase = 1;
                    if (!eval_prepare_block(node, env)) {
                        pop_frame(g, 0);
                        break;
                    }
                }
                if (env->flow != toad_FLOW_NORMAL || frame->base.block_index == node->data.block.count)
                    pop_frame(g, 0);
                else {
                    const toad_node_t *stmt = node->data.block.statements[frame->base.block_index++];
                    if (!eval_named_declaration(stmt)) push_frame(g, stmt, env);
                }
                break;
            case TOAD_NODE_IF:
                if (!frame->phase) {
                    frame->phase = 1;
                    const toad_node_t *branch = eval_condition(node->data.if_stmt.condition, env)
                        ? node->data.if_stmt.if_branch : node->data.if_stmt.else_branch;
                    if (push_frame(g, branch, env)) break;
                }
                pop_frame(g, 0);
                break;
            case TOAD_NODE_SWITCH:
                if (!frame->phase) {
                    frame->phase = 1;
                    if (push_frame(g, eval_switch_body(node, env), env)) break;
                }
                if (eval_is_jump(env->flow)) eval_consume_jump(env, 0);
                pop_frame(g, 0);
                break;
            case TOAD_NODE_FOR:
            case TOAD_NODE_FOR_IN:
            case TOAD_NODE_WHILE:
            case TOAD_NODE_DO_WHILE: {
                toad_gc_iteration(&window);
                int lrc = step_loop(g, frame, node, &action, &input, caller, out);
                if (lrc) return lrc;
                break;
            }
            case TOAD_NODE_TRY_CATCH:
                step_try(g, frame, node);
                break;
            case TOAD_NODE_FLOW:
                if (allow_await && node->data.flow.type == toad_TOKEN_RETURN) {
                    toad_value_t val = node->data.flow.value
                                           ? toad_eval(node->data.flow.value, env)
                                           : (state->is_async_fn ? toad_val_num(0.0) : empty);
                    if (env->aborted || env->flow != toad_FLOW_NORMAL) {
                        toad_value_destroy(&val);
                        pop_frame(g, 0);
                        break;
                    }
                    if (is_async_handle(val)) {
                        frame->phase = 2;
                        *out = gen_clone_value(val, caller);
                        toad_value_destroy(&val);
                        if (caller->aborted) {
                            env->aborted = 1;
                            pop_frame(g, 0);
                            break;
                        }
                        return TOAD_STEP_AWAITING;
                    }
                    env->return_value = val;
                    env->flow = toad_FLOW_RETURN;
                    pop_frame(g, 0);
                    break;
                }
                discard_expression(node, env);
                if (!node->data.flow.value && env->flow == toad_FLOW_RETURN)
                    env->return_value = state->is_async_fn ? toad_val_num(0.0) : empty;
                pop_frame(g, 0);
                break;
            default:
                discard_expression(node, env);
                pop_frame(g, 0);
                break;
        }
    }
    return 0;
}

static void resume_limits(toad_env_t *env, const toad_env_t *caller) {
    env->max_recursion = caller->max_recursion;
    env->curr_recursion = caller->curr_recursion + 1;
    env->max_loop_iterations = caller->max_loop_iterations;
    env->curr_loop_iterations = caller->curr_loop_iterations;
    env->max_nodes = caller->max_nodes;
    env->curr_nodes = caller->curr_nodes;
    env->max_external_value_bytes = caller->max_external_value_bytes;
    env->safe_point = caller->safe_point;
    env->safe_point_user_data = caller->safe_point_user_data;
}

/* Return 1 for a suspension, 0 on completion, -1 on an error. During resume
 * the generator holds a transient reference even if its last binding changes. */
static int generator_step(toad_coroutine_t *g, toad_generator_action_t action,
                          toad_value_t input, toad_env_t *caller, toad_value_t *out) {
    *out = empty;
    if (!g || g->state == TOAD_CORO_RUNNING) {
        throw_error(caller, NULL, "Generator is already running or invalid");
        return -1;
    }
    if (g->state == TOAD_CORO_DONE || (g->state == TOAD_CORO_CREATED && action != TOAD_GEN_NEXT)) {
        if (action == TOAD_GEN_THROW) {
            caller->flow = toad_FLOW_THROW;
            caller->error_value = toad_value_clone_to_env(input, caller);
        } else if (action == TOAD_GEN_RETURN) *out = toad_value_clone_to_env(input, caller);
        if (g->state != TOAD_CORO_DONE) finish_generator(g);
        return caller->flow == toad_FLOW_NORMAL && !caller->aborted ? 0 : -1;
    }
    if (caller->curr_recursion >= caller->max_recursion) {
        caller->aborted = 1;
        snprintf(caller->error_msg, sizeof(caller->error_msg), "Generator recursion limit exceeded");
        return -1;
    }
    generator_t *state = (generator_t *)g;
    const toad_type_t *annotation = state->contract;
    const toad_type_t *contract = (!state->is_async_fn && annotation) ? annotation->children : NULL;
    const toad_type_t *returned = state->is_async_fn ? annotation : (contract ? contract->next : NULL);
    toad_value_t sent = empty;
    int was_awaiting = state->awaiting_resume;
    state->awaiting_resume = 0;
    if (!state->is_async_fn && !was_awaiting && g->state == TOAD_CORO_SUSPENDED &&
        action == TOAD_GEN_NEXT && returned && returned->next && input.type != TOAD_VAL_NULL) {
        const toad_type_t *type = returned->next;
        if (!toad_check_value(type, input, caller, g->body, "Generator input")) return -1;
        if (input.type == TOAD_VAL_VECTOR || input.type == TOAD_VAL_LIST ||
            toad_value_is_object_like(&input)) {
            /* Preserve the caller's container even if the generator expects
             * a different representation for its integer elements. */
            sent = toad_value_clone_to_env(input, caller);
            if (caller->aborted || !toad_materialize_elements(type, &sent, caller)) {
                toad_value_destroy(&sent);
                return -1;
            }
            input = toad_value_borrow(sent);
        }
    }
    if (state->vm_coro) {
        if (action == TOAD_GEN_RETURN && returned && input.type != TOAD_VAL_NULL &&
            !toad_check_value(returned, input, caller, g->body, "Generator return value")) {
            toad_value_destroy(&sent);
            finish_generator(g);
            return -1;
        }
        toad_generator_retain(g);
        g->state = TOAD_CORO_RUNNING;
        int vrc = toad_vm_coro_step(state->vm_coro, action, input, state->contract, caller, out);
        toad_value_destroy(&sent);
        if (vrc == 2) {
            g->state = TOAD_CORO_SUSPENDED;
            toad_generator_release(g);
            return TOAD_STEP_YIELDED;
        }
        if (vrc == 3) {
            g->state = TOAD_CORO_SUSPENDED;
            state->awaiting_resume = 1u;
            toad_generator_release(g);
            return TOAD_STEP_AWAITING;
        }
        finish_generator(g);
        toad_generator_release(g);
        return (vrc == 1 && !caller->aborted && caller->flow == toad_FLOW_NORMAL)
                   ? TOAD_STEP_DONE
                   : TOAD_STEP_ERROR;
    }
    toad_generator_retain(g);
    resume_limits(g->env, caller);
    for (toad_coro_frame_t *f = g->frames; f; f = f->next) {
        toad_env_t *scope = ((toad_generator_frame_t *)f)->scope;
        if (scope) resume_limits(scope, caller);
    }
    g->state = TOAD_CORO_RUNNING;
    int suspended = run_generator(g, action, input, caller, out);
    toad_value_destroy(&sent);
    toad_env_t *env = suspended ? top(g)->active : g->env;
    caller->curr_loop_iterations = env->curr_loop_iterations;
    caller->curr_nodes = env->curr_nodes;
    if (suspended) {
        g->state = TOAD_CORO_SUSPENDED;
        state->awaiting_resume = (suspended == TOAD_STEP_AWAITING) ? 1u : 0u;
    } else {
        toad_value_t result = env->flow == toad_FLOW_RETURN
                                  ? env->return_value
                                  : (state->is_async_fn ? toad_val_num(0.0) : empty);
        if (state->is_async_fn) {
            if (!env->aborted && env->flow != toad_FLOW_THROW && returned) {
                if (returned->kind == TOAD_TYPE_NAME && returned->name &&
                    strcmp(returned->name, "void") == 0) {
                    if (env->flow == toad_FLOW_RETURN) {
                        toad_value_destroy(&env->return_value);
                        env->return_value = empty;
                    }
                    result = empty;
                } else {
                    toad_check_value(returned, result, env, g->body, "Return value");
                }
            }
        } else {
            const toad_type_t *type = state->contract;
            if (!env->aborted && env->flow != toad_FLOW_THROW && type && type->children &&
                type->children->next && !(action == TOAD_GEN_RETURN && result.type == TOAD_VAL_NULL))
                toad_check_value(type->children->next, result, env, g->body, "Generator return value");
        }
        if (env->aborted || env->flow == toad_FLOW_THROW) {
            caller->aborted |= env->aborted;
            caller->error_line = env->error_line;
            caller->error_column = env->error_column;
            memcpy(caller->error_msg, env->error_msg, sizeof(caller->error_msg));
            if (env->flow == toad_FLOW_THROW) {
                caller->flow = toad_FLOW_THROW;
                caller->error_value = toad_value_clone_to_env(env->error_value, caller);
                toad_value_destroy(&result);
            }
        } else {
            *out = toad_value_clone_to_env(result, caller);
            if (!caller->aborted && returned &&
                !(state->is_async_fn && returned->kind == TOAD_TYPE_NAME && returned->name &&
                  strcmp(returned->name, "void") == 0) &&
                !toad_materialize_elements(returned, out, caller))
                toad_value_destroy(out);
        }
        finish_generator(g);
    }
    toad_generator_release(g);
    return caller->aborted || caller->flow != toad_FLOW_NORMAL ? -1 : suspended;
}

toad_value_t toad_async_coro_create(toad_value_t fn, toad_env_t *caller_env) {
    if (!caller_env || fn.type != TOAD_VAL_FUNCTION || !fn.data.function.body ||
        (fn.flags & TOAD_FUNC_FLAG_PROMISE_SETTLER) || toad_func_arg_count(fn) != 0)
        return empty;
    toad_node_t *body = fn.data.function.body;
    if (toad_async_wrapper(body)) {
        const toad_node_t *call = body->data.block.statements[0]->data.flow.value;
        if (call->data.function.arg_count == 1 && call->data.function.args[0] &&
            call->data.function.args[0]->type == TOAD_NODE_FUNCTION_EXPRESSION &&
            call->data.function.args[0]->data.func_def.body) {
            body = call->data.function.args[0]->data.func_def.body;
        }
    }
    toad_env_t *definition = fn.data.function.closure_env ? fn.data.function.closure_env : caller_env;
    toad_env_t *frame = malloc(sizeof(*frame));
    if (!frame) return throw_error(caller_env, body, "Cannot allocate async coroutine frame");
    toad_env_init(frame);
    frame->parent = definition;
    frame->max_recursion = caller_env->max_recursion;
    frame->max_loop_iterations = caller_env->max_loop_iterations;
    frame->max_nodes = caller_env->max_nodes;
    frame->max_external_value_bytes = caller_env->max_external_value_bytes;
    frame->eval_node = caller_env->eval_node;
    frame->exec_script_body = caller_env->exec_script_body;
    frame->try_fast_expr = caller_env->try_fast_expr;
    frame->try_fast_expr_user_data = caller_env->try_fast_expr_user_data;
    frame->safe_point = caller_env->safe_point;
    frame->safe_point_user_data = caller_env->safe_point_user_data;
    frame->current_class = definition->current_class;
    frame->current_method_is_static = definition->current_method_is_static;
    frame->current_method_is_constructor = definition->current_method_is_constructor;
    toad_env_retain(definition);

    if (body->type == TOAD_NODE_BLOCK && body->data.block.has_var && !eval_hoist_vars(body, frame)) {
        toad_env_release(definition);
        toad_env_free(frame);
        free(frame);
        return throw_error(caller_env, body, "Cannot hoist async coroutine variables");
    }

    const toad_type_t *expected = NULL;
    if (body->annotation) {
        const toad_type_t *raw = body->data.block.is_async_body ? body->annotation->children
                                                                : body->annotation;
        if (raw) {
            toad_type_t view = {0};
            const toad_type_t *bound = toad_bind_contract(raw, frame, &frame->arena, &view);
            if (bound == &view) bound = toad_type_copy(bound, &frame->arena);
            expected = bound;
        }
    }

    generator_t *state = calloc(1, sizeof(*state));
    if (!state) {
        toad_env_release(definition);
        toad_env_free(frame);
        free(frame);
        return throw_error(caller_env, body, "Cannot allocate async coroutine");
    }
    state->is_async = 0;
    state->is_async_fn = 1;
    state->stackless_await = 1;
    state->contract = expected;
    if (fn.storage) {
        mem_buffer_retain(fn.storage);
        state->syntax_storage = fn.storage;
    }
    toad_coroutine_t *g = &state->header;
    g->env = frame;
    g->body = body;
    g->ref_count = 1;
    g->state = TOAD_CORO_CREATED;
    if (body->type == TOAD_NODE_BLOCK && !body->data.block.is_generator) {
        const struct toad_bc_chunk_s *achunk = body->data.block.bytecode;
        if (!achunk) achunk = toad_vm_compile_async_body(body);
        if (achunk) state->vm_coro = toad_vm_coro_create(achunk, frame);
    }
    if (!state->vm_coro && !push_frame(g, body, frame)) {
        if (state->syntax_storage) mem_buffer_release(state->syntax_storage);
        toad_env_release(definition);
        toad_env_free(frame);
        free(frame);
        free(g);
        return empty;
    }
    if (!toad_env_track_generator(g)) {
        if (state->vm_coro) {
            toad_vm_coro_destroy(state->vm_coro);
            state->vm_coro = NULL;
        } else {
            pop_frame(g, 1);
        }
        if (state->syntax_storage) mem_buffer_release(state->syntax_storage);
        toad_env_release(definition);
        toad_env_free(frame);
        free(frame);
        free(g);
        return throw_error(caller_env, body, "Cannot track async coroutine frame");
    }
    return (toad_value_t){.type = TOAD_VAL_COROUTINE, .ownership = TOAD_VALUE_OWNED,
                          .data.coroutine.coro = g};
}

void toad_generator_set_stackless_await(toad_coroutine_t *g, int enabled) {
    if (!g) return;
    ((generator_t *)g)->stackless_await = enabled ? 1u : 0u;
}

toad_coro_step_status_t toad_coro_step(toad_coroutine_t *g, toad_generator_action_t action,
                                       toad_value_t input, toad_env_t *caller, toad_value_t *out) {
    return (toad_coro_step_status_t)generator_step(g, action, input, caller, out);
}

toad_value_t toad_generator_result(toad_coroutine_t *g, toad_generator_action_t action,
                                   toad_value_t input, toad_env_t *env) {
    toad_value_t result;
    int rc = generator_step(g, action, input, env, &result);
    /* A return on a new or completed generator bypasses the frame stack. */
    if (rc < 0 || (!rc && eval_generator_is_async(g) && !eval_await_handle(&result, env))) {
        toad_value_destroy(&result);
        return empty;
    }
    toad_value_t entry = toad_val_iter_result(result, !rc);
    toad_value_destroy(&result);
    if (entry.type != TOAD_VAL_OBJECT)
        return throw_error(env, NULL, "Cannot allocate generator result");
    return entry;
}

static toad_value_t async_request(toad_value_t generator, toad_generator_action_t action,
                                  toad_value_t input, toad_env_t *env) {
    /* A single borrowed list preserves integer precision across native dispatch.
     * Admission snapshots the operands and retains the iterator until release. */
    toad_value_t items[] = {toad_value_borrow(generator), toad_val_int(action), toad_value_borrow(input)};
    toad_value_t args = toad_val_list_ex(items, 3, 0);
    return toad_call_internal(TOAD_ASYNC_GENERATOR_NAME, 1, &args, env);
}

int eval_generator_advance(toad_value_t generator, toad_generator_action_t action,
                           toad_value_t input, toad_env_t *env, toad_value_t *out) {
    toad_coroutine_t *g = generator.data.coroutine.coro;
    if (!eval_generator_is_async(g)) return generator_step(g, action, input, env, out);
    *out = empty;
    toad_value_t step = async_request(generator, action, input, env);
    int rc = -1;
    if (eval_await_handle(&step, env)) {
        const toad_value_t *done = toad_map_get_ptr(&step, "done");
        const toad_value_t *value = toad_map_get_ptr(&step, "value");
        if (!done || done->type != TOAD_VAL_BOOL || !value)
            throw_error(env, NULL, "Invalid async generator result");
        else {
            *out = toad_value_clone_to_env(*value, env);
            if (!env->aborted) rc = done->data.boolean ? 0 : 1;
        }
    }
    toad_value_destroy(&step);
    return rc;
}

toad_value_t eval_generator_method(mc_ctx_t *mc) {
    toad_generator_action_t action;
    if (!strcmp(mc->method, "next")) action = TOAD_GEN_NEXT;
    else if (!strcmp(mc->method, "return")) action = TOAD_GEN_RETURN;
    else if (!strcmp(mc->method, "throw")) action = TOAD_GEN_THROW;
    else return throw_error(mc->env, mc->obj_node, "Unknown generator method '%s'", mc->method);
    if (mc->argc > 1)
        return throw_error(mc->env, mc->obj_node, "Generator methods accept at most one argument");
    toad_value_t input = mc->argc ? mc->args[0] : empty;
    toad_coroutine_t *g = mc->obj.data.coroutine.coro;
    if (eval_generator_is_async(g)) return async_request(mc->obj, action, input, mc->env);
    return toad_generator_result(g, action, input, mc->env);
}
