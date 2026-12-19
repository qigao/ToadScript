#include <toad/script.h>
#include "../src/internal.h"
#include "tinytest.h"
#include <math.h>
#include <stdlib.h>

/* TinyTest re-enters the spec for setup, measurement and cleanup. Keep only
 * shared fixture state static. A failed sample must never produce a timing. */
#define MEASURE_RESULT(label, samples, call, key, expected)                \
  do {                                                                     \
    const double want = (expected);                                        \
    const double tolerance = 1e-9 * fmax(1.0, fabs(want));                  \
    check_equal((call), 0);                                                \
    check(fabs(toad_script_get_num(ctx, key) - want) <= tolerance);         \
    benchmark_batch(label, samples) {                                       \
      int rc = (call);                                                     \
      if (rc != 0) check_equal(rc, 0);                                     \
    }                                                                      \
    check(fabs(toad_script_get_num(ctx, key) - want) <= tolerance);         \
  } while (0)

#define MEASURE_BOTH(samples, key, expected)                                  \
  do {                                                                        \
    check_equal(toad_script_compile_ast(ctx, script), 0);                      \
    MEASURE_RESULT("run (warm source)", samples, toad_script_run(ctx, script), \
                   key, expected);                                            \
    MEASURE_RESULT("exec_ast (prepared)", samples, toad_script_exec_ast(ctx),  \
                   key, expected);                                            \
  } while (0)

spec("Toad Benchmark") {
  describe("AST Execution") {
    static toad_script_ctx_t *ctx;

    before_each() {
      ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      check_not_null(ctx);
      ctx->env.max_loop_iterations = 1000000;
      ctx->env.max_nodes = 100000000;
    }

    after_each() {
      toad_script_free(ctx);
      ctx = NULL;
    }

    bench("Loops and Math") {
      MEASURE_RESULT("1000 iters loop", 100,
                     toad_script_run(ctx, "sum = 0; for(i=0; i<1000; i+=1) { sum += i; }"),
                     "sum", 499500.0);
      MEASURE_RESULT("10000 iters loop", 20,
                     toad_script_run(ctx, "sum = 0; for(i=0; i<10000; i+=1) { sum += i; }"),
                     "sum", 49995000.0);
      const char *script =
          "a = 10.5; b = 20.3; for(i=0; i<1000; i+=1) { c = (a*b) + (a/b) - (a+b); }";
      MEASURE_RESULT("complex math 1000", 100, toad_script_run(ctx, script), "c",
                     10.5 * 20.3 + 10.5 / 20.3 - (10.5 + 20.3));
    }

    bench("Re-using context") {
      const char *script = "sum = 0; for (i = 0; i < 1000; i += 1) { sum += i; }";
      MEASURE_RESULT("loop 1000 (re-use ctx)", 100, toad_script_run(ctx, script), "sum", 499500.0);
    }

    describe("Compile vs Run Fixture") {
      static toad_script_compiled_t *compiled;
      after_each() {
        toad_script_compiled_free(compiled);
        compiled = NULL;
      }

      bench("Compile vs Run") {
        const char *script = "sum = 0; for (i = 0; i < 1000; i += 1) { sum += i; }";
        compiled = toad_script_compile(ctx, script);
        check_not_null(compiled);
        MEASURE_RESULT("run (warm source)", 100, toad_script_run(ctx, script), "sum", 499500.0);
        MEASURE_RESULT("exec (compiled)", 100, toad_script_exec(ctx, compiled), "sum", 499500.0);
      }
    }

    bench("Function Overhead") {
      check_equal(toad_script_run(ctx, "function add(a, b) { return a + b; }"), 0);
      const char *direct = "sum = 0; for(i=0; i<1000; i+=1) { sum = sum + 1; }";
      const char *indirect = "sum = 0; for(i=0; i<1000; i+=1) { sum = add(sum, 1); }";
      MEASURE_RESULT("inline add 1000", 100, toad_script_run(ctx, direct), "sum", 1000.0);
      MEASURE_RESULT("func call add 1000", 100, toad_script_run(ctx, indirect), "sum", 1000.0);
    }

    bench("Append nested values") {
      check_equal(toad_script_compile_ast(ctx,
          "items = list();"
          "for (i = 0; i < 600; i += 1) {"
          "  items.push(map { payload: repeat(\"z\", 256) });"
          "}"
          "count = items.length();"), 0);
      MEASURE_RESULT("list.push 600 maps (prepared AST)", 5, toad_script_exec_ast(ctx),
                     "count", 600.0);
    }

    bench("Retained memory accounting") {
      check_equal(toad_script_run(ctx,
          "rows=list();for(i=0;i<8192;i++){rows.push({n:i});}count=rows.length;"),0);
      check_equal(toad_script_get_num(ctx,"count"),8192.0);
      toad_script_memory_stats_t baseline, current;
      check_equal(toad_script_get_memory_stats(ctx,&baseline),0);
      check_true(baseline.context_bytes > 8192 * sizeof(toad_value_t));
      benchmark_batch("memory stats for 8192 maps", 20) {
        int rc = toad_script_get_memory_stats(ctx,&current);
        if (rc != 0) check_equal(rc,0);
        if (current.context_bytes != baseline.context_bytes)
          check_equal(current.context_bytes,baseline.context_bytes);
      }
    }

    bench("Parameter annotations in 1000 calls") {
      const char *untyped =
          "function add(x,y){return x+y;}sum=0;"
          "for(i=0;i<1000;++i)sum=add(sum,i);";
      const char *typed =
          "function add(x:number,y:number):number{return x+y;}sum=0;"
          "for(i=0;i<1000;++i)sum=add(sum,i);";
      check_equal(toad_script_compile_ast(ctx,untyped),0);
      MEASURE_RESULT("untyped scalar parameters",100,toad_script_exec_ast(ctx),"sum",499500.0);
      check_equal(toad_script_compile_ast(ctx,typed),0);
      MEASURE_RESULT("typed scalar parameters",100,toad_script_exec_ast(ctx),"sum",499500.0);
    }

    bench("Small Loop (1,000 iterations)") {
      const char *script = "sum = 0; for (i = 0; i < 1000; i += 1) { sum += i; }";
      MEASURE_BOTH(100, "sum", 499500.0);
    }

    bench("Large Loop (100,000 iterations)") {
      const char *script = "sum = 0; for (i = 0; i < 100000; i += 1) { sum += i; }";
      MEASURE_BOTH(5, "sum", 4999950000.0);
    }

    bench("Arithmetic Intensity (FMA-heavy)") {
      const char *script =
          "a = 1.5; b = 20.7; c = 0.0;"
          "for (i = 0; i < 10000; i += 1) {"
          "  c = (a * b + c) * 0.999 - (a / (b + 1.0));"
          "  a = a + 0.001; b = b - 0.001;"
          "}";
      MEASURE_BOTH(10, "c", 120891.93661644444);
    }

    bench("Nested Loops (100 x 100)") {
      const char *script =
          "total = 0;"
          "for (i = 0; i < 100; i += 1) {"
          "  for (j = 0; j < 100; j += 1) {"
          "    total += i * j;"
          "  }"
          "}";
      MEASURE_BOTH(15, "total", 24502500.0);
    }

    bench("Branchy Code (if/else chain)") {
      const char *script =
          "count = 0;"
          "for (i = 0; i < 10000; i += 1) {"
          "  r = i % 7;"
          "  if (r == 0) { count += 1; }"
          "  else if (r == 1) { count += 2; }"
          "  else if (r == 2) { count += 3; }"
          "  else if (r == 3) { count += 4; }"
          "  else { count += 5; }"
          "}";
      MEASURE_BOTH(10, "count", 35710.0);
    }

    bench("Compound Assignment Ops") {
      const char *script =
          "a = 1.0; b = 2.0; c = 3.0;"
          "for (i = 0; i < 10000; i += 1) {"
          "  a += b; b -= 0.001; c *= 0.9999;"
          "  a /= 1.0001;"
          "}";
      MEASURE_BOTH(10, "a", -24141.05120576505);
    }

    bench("Function Calls in Loop") {
      const char *script =
          "sum = 0;"
          "for (i = 0; i < 5000; i += 1) {"
          "  sum += square(i);"
          "}";
      check_equal(toad_script_run(ctx, "function square(x) { return x * x; }"), 0);
      MEASURE_BOTH(15, "sum", 41654167500.0);
    }

    bench("Comparison-Heavy (min/max search)") {
      const char *script =
          "lo = 0; hi = 0; val = 0;"
          "for (i = 0; i < 10000; i += 1) {"
          "  val = (i * 7 + 13) % 1000;"
          "  if (val > hi) { hi = val; }"
          "  if (val < lo) { lo = val; }"
          "}";
      MEASURE_BOTH(10, "hi", 999.0);
    }

    bench("Switch in Loop") {
      const char *script =
          "total = 0;"
          "for (i = 0; i < 5000; i += 1) {"
          "  m = i % 4;"
          "  switch (m) {"
          "    case 0: { total += 1; }"
          "    case 1: { total += 2; }"
          "    case 2: { total += 3; }"
          "    default: { total += 4; }"
          "  }"
          "}";
      MEASURE_BOTH(15, "total", 12500.0);
    }

    bench("Power & Modulo (math-heavy)") {
      const char *script =
          "sum = 0;"
          "for (i = 1; i < 5000; i += 1) {"
          "  sum += (i ^ 0.5) + (i % 17);"
          "}";
      MEASURE_BOTH(15, "sum", 275651.6977594872);
    }

    bench("Logical Operators (short-circuit)") {
      const char *script =
          "count = 0;"
          "for (i = 0; i < 10000; i += 1) {"
          "  if ((i > 100 && i < 9000) || i % 2 == 0) {"
          "    count += 1;"
          "  }"
          "}";
      MEASURE_BOTH(10, "count", 9450.0);
    }

    bench("Vector Sum (10,000 elements)") {
      const char *script =
          "sum = 0;"
          "for (i = 0; i < n; i += 1) {"
          "  sum += v[i];"
          "}";
      static double data[10000];
      for (int i = 0; i < 10000; ++i) data[i] = (double)i;
      check_equal(toad_script_bind_vec(ctx, "v", data, 10000), 0);
      toad_script_bind_num(ctx, "n", 10000);
      MEASURE_BOTH(20, "sum", 49995000.0);
    }

    bench("Dot Product (1,000 elements)") {
      const char *script =
          "dot = 0;"
          "for (i = 0; i < 1000; i += 1) {"
          "  dot += a[i] * b[i];"
          "}";
      static double a[1000], b[1000];
      for (int i = 0; i < 1000; ++i) {
        a[i] = (double)i * 0.1;
        b[i] = (double)(1000 - i) * 0.1;
      }
      check_equal(toad_script_bind_vec(ctx, "a", a, 1000), 0);
      check_equal(toad_script_bind_vec(ctx, "b", b, 1000), 0);
      MEASURE_BOTH(100, "dot", 1666665.0);
    }

    bench("Map Field Access (pre-bound, 10K reads)") {
      const char *script =
          "sum = 0;"
          "for (i = 0; i < 10000; i += 1) {"
          "  sum += cfg.x * cfg.y + cfg.z;"
          "}";
      check_equal(toad_script_run(ctx, "cfg = map {x: 1.5, y: 2.7, z: 0.3};"), 0);
      MEASURE_BOTH(15, "sum", 43500.0);
    }

    bench("Simple Closure (1 captured var)") {
      const char *setup =
          "function makeAdder(x) {"
          "  return function(y) { return x + y; };"
          "}"
          "add5 = makeAdder(5);";
      const char *script = "result = add5(10);";
      check_equal(toad_script_run(ctx, setup), 0);
      MEASURE_BOTH(1000, "result", 15.0);
    }

    bench("Multiple Captures (2 vars)") {
      const char *setup =
          "function makeCalc(a, b) {"
          "  return function(x) { return a * x + b; };"
          "}"
          "calc = makeCalc(2, 3);";
      const char *script = "result = calc(5);";
      check_equal(toad_script_run(ctx, setup), 0);
      MEASURE_BOTH(1000, "result", 13.0);
    }

    bench("Closure in Loop (1000 calls)") {
      const char *setup =
          "function makeMultiplier(factor) {"
          "  return function(n) { return factor * n; };"
          "}"
          "times3 = makeMultiplier(3);";
      const char *script =
          "sum = 0;"
          "for (i = 1; i <= 1000; i += 1) {"
          "  sum += times3(i);"
          "}";
      check_equal(toad_script_run(ctx, setup), 0);
      MEASURE_BOTH(50, "sum", 1501500.0);
    }

    bench("Complex Closure (3 vars, math)") {
      const char *setup =
          "function makeFormula(a, b, c) {"
          "  return function(x) { return a * x * x + b * x + c; };"
          "}"
          "quadratic = makeFormula(1, -5, 6);";
      const char *script =
          "sum = 0;"
          "for (i = 0; i < 1000; i += 1) {"
          "  sum += quadratic(i);"
          "}";
      check_equal(toad_script_run(ctx, setup), 0);
      MEASURE_BOTH(50, "sum", 330342000.0);
    }

    bench("No Capture (optimized)") {
      const char *setup =
          "function makeConst(c) {"
          "  return function() { return 42; };"
          "}"
          "getC = makeConst(999);";
      const char *script =
          "sum = 0;"
          "for (i = 0; i < 1000; i += 1) {"
          "  sum += getC();"
          "}";
      check_equal(toad_script_run(ctx, setup), 0);
      MEASURE_BOTH(50, "sum", 42000.0);
    }

    bench("Method dispatch in 1000 calls") {
      const char *loop = "sum=0;for(i=0;i<1000;++i)sum+=obj.add(i);";
      check_equal(toad_script_run(ctx,
          "class Unannotated {add(x){return x+1;}}"
          "class Annotated {add(x:number):number{return x+1;}}"
          "class Overloaded {add(x:int64):int64{return x+1;}add(x:string):string{return x;}}"
          "first=new Unannotated();second=new Annotated();third=new Overloaded();obj=first;"),0);
      check_equal(toad_script_compile_ast(ctx,loop),0);
      MEASURE_RESULT("single untyped method",80,toad_script_exec_ast(ctx),"sum",500500.0);
      check_equal(toad_script_run(ctx,"obj=second;"),0);
      check_equal(toad_script_compile_ast(ctx,loop),0);
      MEASURE_RESULT("single typed method",80,toad_script_exec_ast(ctx),"sum",500500.0);
      check_equal(toad_script_run(ctx,"obj=third;"),0);
      check_equal(toad_script_compile_ast(ctx,loop),0);
      MEASURE_RESULT("overloaded integer method",80,toad_script_exec_ast(ctx),"sum",500500.0);
    }

    bench("Compile/Parse Costs") {
      const char *script = "x = 1; y = 2; z = x + y;";
      benchmark_batch("compile/parse only", 1000) {
        toad_script_compiled_t *compiled = toad_script_compile(ctx, script);
        if (!compiled) check_not_null(compiled);
        toad_script_compiled_free(compiled);
      }
    }
  }

  bench("Init/Free Costs") {
    benchmark_batch("init_bare + free", 100) {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_BARE);
      if (!ctx) check_not_null(ctx);
      toad_script_free(ctx);
    }
    benchmark_batch("init_full + free", 100) {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      if (!ctx) check_not_null(ctx);
      toad_script_free(ctx);
    }
  }
}
