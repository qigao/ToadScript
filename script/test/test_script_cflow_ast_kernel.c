#include "../src/internal.h"
#include "tinytest.h"
#include <toad/engine.h>
#include "../src/graph/cflow_ast_kernel.h"

#include <cflow/graph.h>
#include <cflow/plan.h>
#include <cmeta/cmeta.h>

static toad_node_t *ts_kernel_test_lambda(const char *source,
                                            toad_node_t **root_out) {
  toad_node_t *root = toad_parse(source, 0);
  if (root_out) *root_out = root;
  if (!root || root->type != TOAD_NODE_BLOCK ||
      root->data.block.count != 1u)
    return NULL;
  toad_node_t *lambda = root->data.block.statements[0];
  return lambda && lambda->type == TOAD_NODE_FUNCTION_EXPRESSION
             ? lambda
             : NULL;
}

static int ts_kernel_interrupt(void *data) {
  ++*(size_t *)data;
  return 1;
}

spec("Toad CFlow AST kernels") {
  it("isolates parameter bindings across scalar invocations and honors interruption") {
    toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_BARE);
    toad_node_t *root = NULL;
    toad_node_t *lambda = ts_kernel_test_lambda(
        "(x, a_parameter_longer_than_the_inline_slot) => "
        "x + a_parameter_longer_than_the_inline_slot", &root);
    ts_cflow_ast_kernel_binding_t binding = {0};
    const char *error = NULL;
    check_not_null(ctx);
    check_not_null(lambda);
    toad_script_bind_num(ctx, "x", 42);
    check_true(ts_cflow_ast_kernel_bind(&ctx->env, lambda, TS_CMETA_LAMBDA_REDUCE,
                                        &binding, &error));
    check_null(error);
    cmeta_callable copy = binding.callable;
    double x = 2, y = 3, result = 0;
    const void *args[] = {&x, &y};
    check_true(copy.invoke(&copy, &result, args));
    check_equal(result, 5.0);
    x = 7;
    check_true(binding.callable.invoke(&binding.callable, &result, args));
    check_equal(result, 10.0);
    check_equal(toad_script_get_num(ctx, "x"), 42.0);
    size_t hits = 0;
    check_equal(toad_script_set_interrupt(ctx, ts_kernel_interrupt, &hits), 0);
    result = -1;
    check_false(copy.invoke(&copy, &result, args));
    check_equal(result, -1.0);
    check_equal(hits, (size_t)1);
    check_equal(toad_script_get_error_code(ctx), TOAD_SCRIPT_ERROR_CANCELLED);
    check_equal(toad_script_set_interrupt(ctx, NULL, NULL), 0);
    check_equal(toad_script_run(ctx, "x=11;"), 0);
    check_true(copy.invoke(&copy, &result, args));
    check_equal(result, 10.0);
    check_equal(toad_script_get_num(ctx, "x"), 11.0);
    ts_cflow_ast_kernel_binding_destroy(&binding);
    toad_free(root);
    toad_script_free(ctx);
  }

  it("executes filter and map AST kernels through a compiled CFlow plan") {
    toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_BARE);
    toad_node_t *filter_root = NULL;
    toad_node_t *map_root = NULL;
    toad_node_t *filter_lambda =
        ts_kernel_test_lambda("x => x > 0", &filter_root);
    toad_node_t *map_lambda =
        ts_kernel_test_lambda("x => x * 2", &map_root);
    ts_cflow_ast_kernel_binding_t filter_binding = {0};
    ts_cflow_ast_kernel_binding_t map_binding = {0};
    cflow_graph graph = {0};
    cflow_plan plan = {0};
    cflow_result result = {0};
    cflow_result repeated = {0};
    const cflow_subgraph *surface = NULL;
    const char *error = NULL;
    const double input[] = {-2.0, 0.0, 3.0};
    const double repeated_input[] = {1.0, 2.0};

    graph.root = CMETA_INVALID_ID;
    check_not_null(ctx);
    check_not_null(filter_lambda);
    check_not_null(map_lambda);

    check_true(ts_cflow_ast_kernel_bind(
        &ctx->env, filter_lambda, TS_CMETA_LAMBDA_FILTER,
        &filter_binding, &error));
    check_null(error);
    check_true(ts_cflow_ast_kernel_bind(
        &ctx->env, map_lambda, TS_CMETA_LAMBDA_MAP,
        &map_binding, &error));
    check_null(error);
    check_true(cmeta_callable_contract_valid(filter_binding.callable));
    check_true(cmeta_callable_contract_valid(map_binding.callable));

    cflow_graph_init(&graph, &cmeta_type_double);
    check_null(graph.error);
    check_true(cflow_graph_add(
        &graph, CFLOW_OP_FILTER, filter_binding.callable, NULL));
    check_true(cflow_graph_add(
        &graph, CFLOW_OP_MAP, map_binding.callable, NULL));

    surface = cflow_graph_subgraph(&graph, graph.root);
    check_not_null(surface);
    check((surface->node_count) == ((size_t)3u));
    check((surface->nodes[0].op) == (CFLOW_OP_INPUT));
    check((surface->nodes[1].op) == (CFLOW_OP_FILTER));
    check((surface->nodes[2].op) == (CFLOW_OP_MAP));
    check_true(cmeta_callable_same(
        surface->nodes[1].fn, filter_binding.callable));
    check_true(cmeta_callable_same(
        surface->nodes[2].fn, map_binding.callable));

    check_true(cflow_plan_compile_surface(&plan, &graph, NULL));
    check_true(cflow_plan_eval_array(
        &plan, input, sizeof(input) / sizeof(input[0]), &result));

    check_true(cmeta_type_equal(result.type, &cmeta_type_double));
    check((result.count) == ((size_t)1u));
    check_not_null(result.data);
    check((((const double *)result.data)[0]) == (6.0));

    check_true(cflow_plan_eval_array(
        &plan, repeated_input,
        sizeof(repeated_input) / sizeof(repeated_input[0]), &repeated));
    check_true(cmeta_type_equal(repeated.type, &cmeta_type_double));
    check((repeated.count) == ((size_t)2u));
    check((((const double *)repeated.data)[0]) == (2.0));
    check((((const double *)repeated.data)[1]) == (4.0));

    /* CFlow snapshots copy callable by value but borrow the captured kernel
     * pointer. Destroy all result/plan/graph users before the Toad owner. */
    cflow_result_destroy(&repeated);
    cflow_result_destroy(&result);
    cflow_plan_destroy(&plan);
    cflow_graph_destroy(&graph);
    ts_cflow_ast_kernel_binding_destroy(&map_binding);
    ts_cflow_ast_kernel_binding_destroy(&filter_binding);
    toad_free(map_root);
    toad_free(filter_root);
    toad_script_free(ctx);
  }

  it("executes a seeded reduce AST kernel through a reusable CFlow plan") {
    toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_BARE);
    toad_node_t *root = NULL;
    toad_node_t *lambda =
        ts_kernel_test_lambda("(acc, x) => acc + x", &root);
    ts_cflow_ast_kernel_binding_t binding = {0};
    cflow_graph graph = {0};
    cflow_plan plan = {0};
    cflow_result result = {0};
    cflow_result empty = {0};
    const char *error = NULL;
    const double seed = 10.0;
    const double input[] = {1.0, 2.0, 3.0};

    graph.root = CMETA_INVALID_ID;
    check_not_null(ctx);
    check_not_null(lambda);
    check_true(ts_cflow_ast_kernel_bind(
        &ctx->env, lambda, TS_CMETA_LAMBDA_REDUCE, &binding, &error));
    check_null(error);
    check_true(cmeta_callable_contract_valid(binding.callable));

    cflow_graph_init(&graph, &cmeta_type_double);
    check_null(graph.error);
    check_true(cflow_graph_reduce_seeded(&graph, binding.callable, &seed));
    check_true(cflow_plan_compile_surface(&plan, &graph, NULL));

    check_true(cflow_plan_eval_array(
        &plan, input, sizeof(input) / sizeof(input[0]), &result));
    check((result.count) == ((size_t)1u));
    check_not_null(result.data);
    check((((const double *)result.data)[0]) == (16.0));

    check_true(cflow_plan_eval_array(&plan, NULL, 0u, &empty));
    check((empty.count) == ((size_t)1u));
    check_not_null(empty.data);
    check((((const double *)empty.data)[0]) == (10.0));

    cflow_result_destroy(&empty);
    cflow_result_destroy(&result);
    cflow_plan_destroy(&plan);
    cflow_graph_destroy(&graph);
    ts_cflow_ast_kernel_binding_destroy(&binding);
    toad_free(root);
    toad_script_free(ctx);
  }

  it("rejects captured lambdas before AST kernel binding") {
    toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_BARE);
    toad_node_t *root = NULL;
    toad_node_t *lambda =
        ts_kernel_test_lambda("x => x * factor", &root);
    ts_cflow_ast_kernel_binding_t binding = {0};
    const char *error = NULL;

    check_not_null(ctx);
    check_not_null(lambda);
    check_false(ts_cflow_ast_kernel_bind(
        &ctx->env, lambda, TS_CMETA_LAMBDA_MAP, &binding, &error));
    check_not_null(error);
    check_null(binding.owner);

    toad_free(root);
    toad_script_free(ctx);
  }
}
