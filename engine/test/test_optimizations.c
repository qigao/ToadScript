/**
 * @file test_optimizations.c
 * @brief Tests for engine lookup and evaluation behavior.
 */

#include <toad/engine.h>
#include "tinytest.h"
#include <stdio.h>
#include <time.h>

static toad_env_t env;
static toad_node_t *ast;

static toad_value_t eval_source(const char *source) {
  ast = toad_parse(source, 0);
  check_not_null(ast);
  return toad_eval(ast, &env);
}

spec("Engine optimization and reliability") {
  before_each() {
    toad_env_init(&env);
  }

  after_each() {
    toad_free(ast);
    ast = NULL;
    toad_env_free(&env);
  }

  group("Variable lookup") {
    it("retrieves all 1000 stored values from the hash table") {
      enum { VARIABLE_COUNT = 1000 };
      for (int i = 0; i < VARIABLE_COUNT; ++i) {
        char name[32];
        snprintf(name, sizeof(name), "var_%d", i);
        toad_env_set(&env, name, toad_val_num(i));
      }

      int count = 0;
      clock_t start = clock();
      for (; count < VARIABLE_COUNT; ++count) {
        char name[32];
        snprintf(name, sizeof(name), "var_%d", count);
        toad_value_t value = toad_env_get(&env, name);
        if (value.type != TOAD_VAL_NUMBER || value.data.number != count) break;
      }
      double ms = (double)(clock() - start) / CLOCKS_PER_SEC * 1000;
      check(count == VARIABLE_COUNT, "unexpected value for var_%d", count);

      printf("  %d lookups: %.2f ms\n", VARIABLE_COUNT, ms);
      if (ms >= 10.0) printf("  Warning: lookups took at least 10 ms\n");
    }

    it("resolves values from the deepest of ten scopes") {
      enum { CHILD_SCOPE_COUNT = 9, VARIABLES_PER_SCOPE = 100, LOOKUP_COUNT = 10000 };
      toad_env_t children[CHILD_SCOPE_COUNT];
      toad_env_t *parent = &env;
      for (int i = 0; i < CHILD_SCOPE_COUNT; ++i) {
        toad_env_init_child(&children[i], parent);
        parent = &children[i];
        int depth = i + 1;
        for (int j = 0; j < VARIABLES_PER_SCOPE; ++j) {
          char name[32];
          snprintf(name, sizeof(name), "var_%d_%d", depth, j);
          toad_env_set_local(parent, name, toad_val_num(depth * VARIABLES_PER_SCOPE + j));
        }
      }

      int count = 0;
      clock_t start = clock();
      for (; count < LOOKUP_COUNT; ++count) {
        toad_value_t value = toad_env_get(parent, "var_9_99");
        if (value.type != TOAD_VAL_NUMBER || value.data.number != 999.0) break;
      }
      double ms = (double)(clock() - start) / CLOCKS_PER_SEC * 1000;

      for (int i = CHILD_SCOPE_COUNT - 1; i >= 0; --i) toad_env_free(&children[i]);
      check(count == LOOKUP_COUNT, "unexpected value for var_9_99 on lookup %d", count);

      double us_per_lookup = ms * 1000 / LOOKUP_COUNT;
      printf("  %d nested-scope lookups: %.2f ms (%.2f us per lookup)\n",
             LOOKUP_COUNT, ms, us_per_lookup);
      if (us_per_lookup >= 10.0) printf("  Warning: average lookup took at least 10 us\n");
    }
  }

  group("Evaluation") {
    it("throws on division by zero") {
      eval_source("1 / 0");
      check_equal(env.flow, toad_FLOW_THROW);
    }

    it("throws on modulo by zero") {
      eval_source("10 % 0");
      check_equal(env.flow, toad_FLOW_THROW);
    }

    it("throws on an out-of-bounds vector index") {
      eval_source("arr = [1,2,3]; arr[10]");
      check_equal(env.flow, toad_FLOW_THROW);
    }

    it("throws on a negative vector index") {
      eval_source("arr = [1,2,3]; arr[-1]");
      check_equal(env.flow, toad_FLOW_THROW);
    }

    it("throws when subtracting an integer from a string") {
      eval_source("\"hello\" - 5");
      check_equal(env.flow, toad_FLOW_THROW);
    }

    it("catches division by zero and updates an outer binding") {
      eval_source("result = 0; try { x = 1 / 0; } catch (e) { result = 42; }");

      toad_value_t result = toad_env_get(&env, "result");
      check_equal(env.flow, toad_FLOW_NORMAL);
      check_equal(result.type, TOAD_VAL_INTEGER);
      check_equal(result.data.integer, INT64_C(42));
    }

    it("preserves integer arithmetic and reads a numeric vector element") {
      toad_value_t result = eval_source("x = 10; y = 20; z = x + y * 2; arr = [1,2,3]; arr[1]");

      toad_value_t z = toad_env_get(&env, "z");
      check_equal(env.flow, toad_FLOW_NORMAL);
      check_equal(z.type, TOAD_VAL_INTEGER);
      check_equal(z.data.integer, INT64_C(50));
      check_equal(result.type, TOAD_VAL_NUMBER);
      check_equal(result.data.number, 2.0);
    }
  }
}
