/**
 * @file test_simple_opt.c
 * @brief Basic hash table and evaluation regression tests.
 */

#include <toad/engine.h>
#include "tinytest.h"
#include <stdio.h>
#include <time.h>

spec("Engine basic lookup and error handling") {
  static toad_env_t env;
  static toad_node_t *ast;

  before_each() {
    toad_env_init(&env);
  }

  after_each() {
    toad_free(ast);
    ast = NULL;
    toad_env_free(&env);
  }

  it("stores and retrieves two numeric variables") {
    toad_env_set(&env, "x", toad_val_num(10));
    toad_env_set(&env, "y", toad_val_num(20));

    toad_value_t x = toad_env_get(&env, "x");
    toad_value_t y = toad_env_get(&env, "y");
    check_equal(x.type, TOAD_VAL_NUMBER);
    check_equal(x.data.number, 10.0);
    check_equal(y.type, TOAD_VAL_NUMBER);
    check_equal(y.data.number, 20.0);
  }

  it("throws on division by zero") {
    ast = toad_parse("1 / 0", 0);
    check_not_null(ast);
    toad_eval(ast, &env);
    check_equal(env.flow, toad_FLOW_THROW);
  }

  it("throws on an out-of-bounds vector index") {
    ast = toad_parse("arr = [1,2,3]; arr[10]", 0);
    check_not_null(ast);
    toad_eval(ast, &env);
    check_equal(env.flow, toad_FLOW_THROW);
  }

  it("catches division by zero and stores an integer result") {
    ast = toad_parse("result = 0; try { x = 1/0; } catch(e) { result = 42; }", 0);
    check_not_null(ast);
    toad_eval(ast, &env);

    toad_value_t result = toad_env_get(&env, "result");
    check_equal(env.flow, toad_FLOW_NORMAL);
    check_equal(result.type, TOAD_VAL_INTEGER);
    check_equal(result.data.integer, INT64_C(42));
  }

  it("retrieves values after repeated hash table lookups") {
    enum { VARIABLE_COUNT = 100, LOOKUP_ROUNDS = 1000 };
    for (int i = 0; i < VARIABLE_COUNT; ++i) {
      char name[32];
      snprintf(name, sizeof(name), "var_%d", i);
      toad_env_set(&env, name, toad_val_num(i));
    }

    clock_t start = clock();
    toad_value_t last = {0};
    for (int round = 0; round < LOOKUP_ROUNDS; ++round) {
      for (int i = 0; i < VARIABLE_COUNT; ++i) {
        char name[32];
        snprintf(name, sizeof(name), "var_%d", i);
        last = toad_env_get(&env, name);
      }
    }
    double ms = (double)(clock() - start) / CLOCKS_PER_SEC * 1000;
    check_equal(last.type, TOAD_VAL_NUMBER);
    check_equal(last.data.number, (double)(VARIABLE_COUNT - 1));

    printf("  %d lookups: %.2f ms (%.3f us per lookup)\n",
           LOOKUP_ROUNDS * VARIABLE_COUNT, ms, ms * 1000 / (LOOKUP_ROUNDS * VARIABLE_COUNT));
    if (ms >= 100.0) printf("  Warning: lookups took at least 100 ms\n");
  }
}
