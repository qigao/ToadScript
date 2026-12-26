/**
 * @file bench_script_ast.c
 * @brief Performance benchmarks for the native AST execution APIs
 */

#include <toad/script.h>
#include "../src/internal.h"
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
static double get_time_ms(void) {
  LARGE_INTEGER freq, counter;
  if (!QueryPerformanceFrequency(&freq) || !QueryPerformanceCounter(&counter)) {
    fprintf(stderr, "Performance counter unavailable\n");
    exit(1);
  }
  return (double)counter.QuadPart * 1000.0 / (double)freq.QuadPart;
}
#else
#include <time.h>
static double get_time_ms(void) {
  struct timespec tv;
  if (clock_gettime(CLOCK_MONOTONIC, &tv) != 0) {
    perror("clock_gettime");
    exit(1);
  }
  return tv.tv_sec * 1000.0 + tv.tv_nsec / 1000000.0;
}
#endif

typedef struct {
  const char *name;
  const char *script;
  const char *result_var;
  int iterations;
  int warmup;
  int bind_vector;
  int check_retained_bytes;
  double expected;
} benchmark_t;

static toad_script_ctx_t *new_bench_ctx(const double *vector) {
  toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
  if (!ctx) {
    fprintf(stderr, "Failed to initialize benchmark context\n");
    return NULL;
  }
  ctx->env.max_loop_iterations = 10000000;
  ctx->env.max_nodes = 100000000;
  if (vector && toad_script_bind_vec(ctx, "data", vector, 1000) != 0) {
    fprintf(stderr, "Failed to bind benchmark vector\n");
    toad_script_free(ctx);
    return NULL;
  }
  return ctx;
}

static int same_result(double a, double b) {
  if (!isfinite(a) || !isfinite(b)) return 0;
  double diff = fabs(a - b);
  double scale = fmax(fmax(fabs(a), fabs(b)), 1.0);
  return diff <= scale * 1e-9;
}

static const char *error_or_empty(toad_script_ctx_t *ctx) {
  const char *err = toad_script_get_error(ctx);
  return err ? err : "";
}

static int text_matches_filter(const char *text, const char *filter) {
  return !filter || !filter[0] || (text && strstr(text, filter));
}

static int parse_iterations(const char *text) {
  int count = 0;
  for (; *text; ++text) {
    if (*text < '0' || *text > '9') return 0;
    int digit = *text - '0';
    if (count > (INT_MAX - digit) / 10) return 0;
    count = count * 10 + digit;
  }
  return count;
}

static benchmark_t scaled_benchmark(benchmark_t bench, int quick) {
  if (!quick) return bench;
  bench.iterations = bench.iterations > 10 ? bench.iterations / 10 : bench.iterations;
  bench.warmup = bench.warmup > 1 ? bench.warmup / 2 : bench.warmup;
  if (bench.iterations < 1) bench.iterations = 1;
  if (bench.warmup < 1) bench.warmup = 1;
  return bench;
}

enum { MAX_SAMPLES = 100, PREPARE_SAMPLES = 30 };
typedef enum { WARM_SOURCE, AST_CACHE, PREPARED, COMPILED, PATH_COUNT } bench_path_t;

static const char *const path_names[PATH_COUNT] = {
    "run (warm source)", "run_jit (AST cache)", "exec_ast (prepared)", "exec (compiled)"};

typedef struct {
  double elapsed_ms;
  double samples[MAX_SAMPLES];
  int count;
  int batch;
  toad_script_memory_stats_t warm, end;
} measurement_t;

static int compare_time(const void *a, const void *b) {
  double x = *(const double *)a, y = *(const double *)b;
  return (x > y) - (x < y);
}

static double percentile(const measurement_t *m, int percent) {
  /* Nearest rank on sorted per-run batch means. */
  int rank = (m->count * percent + 99) / 100;
  return m->samples[rank - 1];
}

static void print_distribution(const char *name, measurement_t *m) {
  qsort(m->samples, (size_t)m->count, sizeof(m->samples[0]), compare_time);
  printf("  %s p50=%.3f us p95=%.3f us", name, percentile(m, 50), percentile(m, 95));
  if (m->count >= 100) printf(" p99=%.3f us", percentile(m, 99));
  printf(" (%d samples, %d runs/sample)\n", m->count, m->batch);
}

static int run_batch(bench_path_t path, toad_script_ctx_t *ctx, const char *source,
                     toad_script_compiled_t *plan, int iterations) {
  for (int i = 0; i < iterations; ++i) {
    int rc;
    switch (path) {
    case WARM_SOURCE: rc = toad_script_run(ctx, source); break;
    case AST_CACHE: rc = toad_script_run_jit(ctx, source); break;
    case PREPARED: rc = toad_script_exec_ast(ctx); break;
    case COMPILED: rc = toad_script_exec(ctx, plan); break;
    default: return -1;
    }
    if (rc != 0) {
      fprintf(stderr, "%s failed: %s\n", path_names[path], error_or_empty(ctx));
      return -1;
    }
  }
  return 0;
}

static int result_ok(const benchmark_t *bench, bench_path_t path, toad_script_ctx_t *ctx) {
  double value = toad_script_get_num(ctx, bench->result_var ? bench->result_var : "sum");
  if (same_result(value, bench->expected)) return 1;
  fprintf(stderr, "%s: %s expected %.15g, got %.15g\n", bench->name, path_names[path],
          bench->expected, value);
  return 0;
}

/* All workloads finish their tasks before returning. Check outside the
 * timed section, including between batches of the long-lived session. */
static int measure_idle(bench_path_t path, toad_script_ctx_t *ctx,
                        toad_script_memory_stats_t *stats) {
  if (toad_script_get_memory_stats(ctx, stats) != 0) {
    fprintf(stderr, "Failed to measure %s: %s\n", path_names[path], error_or_empty(ctx));
    return 0;
  }
  size_t active = toad_script_task_active_count(ctx);
  if (active == 0 && stats->task_bytes == 0) return 1;
  fprintf(stderr, "%s left %zu tasks and %zu task bytes\n", path_names[path],
          active, stats->task_bytes);
  return 0;
}

static int benchmark_prepare(const benchmark_t *bench, const double *vector,
                             measurement_t *m) {
  m->batch = 1;
  for (int i = 0; i < PREPARE_SAMPLES; ++i) {
    toad_script_ctx_t *ctx = new_bench_ctx(vector);
    if (!ctx) return -1;
    double start = get_time_ms();
    int rc = toad_script_compile_ast(ctx, bench->script);
    double elapsed = get_time_ms() - start;
    if (rc != 0) fprintf(stderr, "compile_ast failed: %s\n", error_or_empty(ctx));
    toad_script_free(ctx);
    if (rc != 0 || elapsed < 0.0) return -1;
    m->elapsed_ms += elapsed;
    m->samples[m->count++] = elapsed * 1000.0;
  }
  return 0;
}

static int run_benchmark(const benchmark_t *bench) {
  double data[1000];
  const double *vector = NULL;
  if (bench->bind_vector) {
    for (int i = 0; i < 1000; ++i) data[i] = (double)i;
    vector = data;
  }

  toad_script_ctx_t *contexts[PATH_COUNT] = {0};
  toad_script_compiled_t *plan = NULL;
  measurement_t metrics[PATH_COUNT] = {0}, cold = {0};
  int status = 1;
  printf("\n=== %s ===\n", bench->name);
  printf("Script: %s\n", bench->script);
  printf("Iterations: %d (warmup: %d)\n", bench->iterations, bench->warmup);
  int samples = bench->iterations > MAX_SAMPLES ? MAX_SAMPLES : bench->iterations;
  while (bench->iterations % samples != 0) --samples;
  int batch = bench->iterations / samples;

  for (int i = 0; i < PATH_COUNT; ++i) {
    toad_script_ctx_t *ctx = contexts[i] = new_bench_ctx(vector);
    if (!ctx) goto done;
    if (i == PREPARED && toad_script_compile_ast(ctx, bench->script) != 0) {
      fprintf(stderr, "compile_ast failed: %s\n", error_or_empty(ctx));
      goto done;
    }
    if (i == COMPILED) {
      plan = toad_script_compile(ctx, bench->script);
      if (!plan) {
        fprintf(stderr, "compile failed: %s\n", error_or_empty(ctx));
        goto done;
      }
    }
    metrics[i].batch = batch;
    if (run_batch((bench_path_t)i, ctx, bench->script, plan, bench->warmup) != 0 ||
        !result_ok(bench, (bench_path_t)i, ctx)) goto done;
    if (!measure_idle((bench_path_t)i, ctx, &metrics[i].warm)) goto done;
  }

  /* Rotate the starting path so that a frequency change or a noisy interval
   * does not consistently favor one API. Validate each batch outside timing. */
  for (int sample = 0; sample < samples; ++sample) {
    for (int j = 0; j < PATH_COUNT; ++j) {
      bench_path_t path = (bench_path_t)((j + sample) % PATH_COUNT);
      toad_script_ctx_t *ctx = contexts[path];
      double start = get_time_ms();
      if (run_batch(path, ctx, bench->script, plan, batch) != 0) goto done;
      double elapsed = get_time_ms() - start;
      if (elapsed < 0 || !result_ok(bench, path, ctx)) goto done;
      measurement_t *m = &metrics[path];
      m->elapsed_ms += elapsed;
      m->samples[m->count++] = elapsed * 1000.0 / batch;
      if (bench->check_retained_bytes) {
        if (!measure_idle(path, ctx, &m->end)) goto done;
        if (m->end.context_bytes != m->warm.context_bytes) {
          fprintf(stderr, "%s after %d runs: retained %zu bytes, expected %zu\n",
                  path_names[path], (sample + 1) * batch, m->end.context_bytes,
                  m->warm.context_bytes);
          goto done;
        }
      }
    }
  }
  if (benchmark_prepare(bench, vector, &cold) != 0) goto done;
  for (int i = 0; i < PATH_COUNT; ++i) {
    measurement_t *m = &metrics[i];
    if (!bench->check_retained_bytes &&
        !measure_idle((bench_path_t)i, contexts[i], &m->end)) goto done;
    printf("  %s: %.3f ms total, %.6f ms/run\n", path_names[i], m->elapsed_ms,
           m->elapsed_ms / bench->iterations);
    print_distribution(path_names[i], m);
    printf("  %s memory warm=%zu end=%zu peak=%zu bytes\n", path_names[i],
           m->warm.context_bytes, m->end.context_bytes, m->end.peak_context_bytes);
  }
  printf("  compile_ast (cold): %.3f us/prepare (%d samples)\n",
         cold.elapsed_ms * 1000.0 / cold.count, cold.count);
  print_distribution("compile_ast (cold)", &cold);
  printf("  Result: %.6f (matched independent reference across execution APIs)\n",
         bench->expected);
  fflush(stdout);
  status = 0;

done:
  toad_script_compiled_free(plan);
  for (int i = 0; i < PATH_COUNT; ++i) toad_script_free(contexts[i]);
  return status;
}

int main(int argc, char **argv) {
  const char *filter = NULL;
  int list_only = 0;
  int quick = 0;
  int iterations = 0;

  for (int i = 1; i < argc; ++i) {
    if (strcmp(argv[i], "--list") == 0) {
      list_only = 1;
    } else if (!iterations && strcmp(argv[i], "--quick") == 0) {
      quick = 1;
    } else if (!quick && !iterations && strcmp(argv[i], "--iterations") == 0 && i + 1 < argc) {
      iterations = parse_iterations(argv[++i]);
      if (!iterations) {
        fprintf(stderr, "--iterations expects a decimal count in [1, %d]\n", INT_MAX);
        return 2;
      }
    } else if (strcmp(argv[i], "--filter") == 0 && i + 1 < argc) {
      filter = argv[++i];
    } else {
      fprintf(stderr, "Usage: %s [--list] [--quick | --iterations count] [--filter text]\n", argv[0]);
      return 2;
    }
  }

  printf("Toad AST Performance Benchmarks\n");
  printf("======================================\n");

  double sine = 0, roots = 0, mixed = 0, complex_sum = 0;
  for (int i = 0; i < 10000; ++i) {
    sine += sin(i * 0.001);
    roots += sqrt(i);
    mixed += sin(i) + cos(i) + sqrt(i);
    complex_sum += (sin(i) * cos(i) + sqrt(i * i + 1.0)) / (i + 1);
  }
  benchmark_t benchmarks[] = {
      {.name = "Short Arithmetic",
       .script = "sum = 40 + 2;",
       .expected = 42,
       .iterations = 100000,
       .warmup = 100},

      /* Pure computation */
      {.name = "Pure Loop (100k iterations)",
       .script = "sum = 0; for (i = 0; i < 100000; i += 1) { sum += i; }",
       .expected = 4999950000.0,
       .iterations = 100,
       .warmup = 10},

      {.name = "Nested Loop (10k iterations)",
       .script = "sum = 0; for (i = 0; i < 100; i += 1) { for (j = 0; j < 100; j += 1) { sum "
                 "+= 1; } }",
       .expected = 10000,
       .iterations = 100,
       .warmup = 10},

      /* Math functions */
      {.name = "Math Functions (sin, 10k iterations)",
       .script = "sum = 0; for (i = 0; i < 10000; i += 1) { sum += sin(i * 0.001); }",
       .expected = sine,
       .iterations = 100,
       .warmup = 10},

      {.name = "Math Functions (sqrt, 10k iterations)",
       .script = "sum = 0; for (i = 0; i < 10000; i += 1) { sum += sqrt(i); }",
       .expected = roots,
       .iterations = 100,
       .warmup = 10},

      {.name = "Math Functions (mixed, 10k iterations)",
       .script = "sum = 0; for (i = 0; i < 10000; i += 1) { sum += sin(i) + cos(i) + sqrt(i); "
                 "}",
       .expected = mixed,
       .iterations = 100,
       .warmup = 10},

      /* Arithmetic */
      {.name = "Arithmetic Operations (100k iterations)",
       .script = "sum = 0; for (i = 0; i < 100000; i += 1) { sum += (i * 2 + 3) / 4 - 1; }",
       .expected = 2499950000.0,
       .iterations = 100,
       .warmup = 10},

      /* Conditionals */
      {.name = "Conditional Branches (100k iterations)",
       .script = "sum = 0; for (i = 0; i < 100000; i += 1) { if (i % 2 == 0) { sum += i; } "
                 "else { sum -= i; } }",
       .expected = -50000,
       .iterations = 100,
       .warmup = 10},

      /* Break/Continue */
      {.name = "Break/Continue (100k iterations)",
       .script = "sum = 0; i = 0; while (i < 100000) { i += 1; if (i % 10 == 0) { continue; } "
                 "if (i > 50000) { break; } sum += i; }",
       .expected = 1125000000,
       .iterations = 100,
       .warmup = 10},

      /* Function calls */
      {.name = "Function Calls (10k iterations)",
       .script = "function double(x) { return x * 2; } sum = 0; for (i = 0; i < 10000; i += 1) { "
                 "sum += double(i); }",
       .expected = 99990000,
       .iterations = 100,
       .warmup = 10},

      /* OOP helper lowering */
      {.name = "OOP Direct Field Read/Write (10k iterations)",
       .script = "class Counter {"
                 "  value: number;"
                 "  constructor(value) { this.value = value; }"
                 "};"
                 "c = new Counter(0.0);"
                 "sum = 0;"
                 "for (i = 0; i < 10000; i += 1) { c.value = c.value + 1; sum += c.value; }",
       .expected = 50005000,
       .iterations = 50,
       .warmup = 5},

      {.name = "OOP Method Field Read/Write (10k iterations)",
       .script = "class Counter {"
                 "  value: number;"
                 "  constructor(value) { this.value = value; }"
                 "  bump(delta) { this.value = this.value + delta; return this.value; }"
                 "};"
                 "c = new Counter(0.0);"
                 "sum = 0;"
                 "for (i = 0; i < 10000; i += 1) { sum += c.bump(1); }",
       .expected = 50005000,
       .iterations = 50,
       .warmup = 5},

      {.name = "OOP Method Calls (10k iterations)",
       .script = "class Accumulator {"
                 "  base: number;"
                 "  constructor(base) { this.base = base; }"
                 "  add(x) { return this.base + x; }"
                 "};"
                 "a = new Accumulator(2.0);"
                 "sum = 0;"
                 "for (i = 0; i < 10000; i += 1) { sum += a.add(i); }",
       .expected = 50015000,
       .iterations = 50,
       .warmup = 5},

      {.name = "OOP Inherited Method Calls (10k iterations)",
       .script = "class Base { value(x) { return x + 1; } };"
                 "class Child extends Base { value(x) { return super.value(x) + 1; } };"
                 "c = new Child();"
                 "sum = 0;"
                 "for (i = 0; i < 10000; i += 1) { sum += c.value(i); }",
       .expected = 50015000,
       .iterations = 50,
       .warmup = 5},

      {.name = "OOP Inherited Setup Only",
       .script = "class Base { value(x) { return x + 1; } };"
                 "class Child extends Base { value(x) { return super.value(x) + 1; } };"
                 "c = new Child();"
                 "sum = 1;",
       .expected = 1,
       .iterations = 100,
       .warmup = 10},

      {.name = "OOP Inherited Method Calls (100k iterations)",
       .script = "class Base { value(x) { return x + 1; } };"
                 "class Child extends Base { value(x) { return super.value(x) + 1; } };"
                 "c = new Child();"
                 "sum = 0;"
                 "for (i = 0; i < 100000; i += 1) { sum += c.value(i); }",
       .expected = 5000150000.0,
       .iterations = 20,
       .warmup = 5},

      /* Complex expression */
      {.name = "Complex Expression (10k iterations)",
       .script = "sum = 0; for (i = 0; i < 10000; i += 1) { sum += (sin(i) * cos(i) + sqrt(i * "
                 "i + 1)) / (i + 1); }",
       .expected = complex_sum,
       .iterations = 50,
       .warmup = 5},
      {.name = "Vector Access (pre-bound, 10k iterations)",
       .script = "sum = 0; for (i = 0; i < 10000; i += 1) { sum += data[i % 1000]; }",
       .expected = 4995000,
       .iterations = 100,
       .warmup = 10,
       .bind_vector = 1},

      {.name = "Short Typed Call",
       .script = "function inc(n:number):number{return n+1;}let sum:number=inc(41);",
       .expected = 42,
       .iterations = 10000,
       .warmup = 20},
      {.name = "Closure Updates (1k calls)",
       .script = "function counter(){let n=0;return ()=>++n;}c=counter();sum=0;"
                 "for(let j=0;j<1000;j++){sum+=c();}",
       .expected = 500500,
       .iterations = 100,
       .warmup = 5},
      {.name = "Typed Array Callbacks (1k inputs)",
       .script = "sum=data.filter((x:number)=>x%2===0).map((x:number)=>x+1)"
                 ".reduce((s:number,x:number)=>s+x,0);",
       .expected = 250000,
       .iterations = 100,
       .warmup = 5,
       .bind_vector = 1},
      {.name = "Stable Sorted Copy (1k inputs)",
       .script = "let ordered=data.toReversed().toSorted();"
                 "sum=ordered[0]+4*ordered[250]+2*ordered[500]+ordered[999];",
       .expected = 2999,
       .iterations = 200,
       .warmup = 5,
       .bind_vector = 1},
      {.name = "Stable Callback Sort (64 records)",
       .script = "let rows=Array.from(data.slice(0,64),v=>({group:v%4,rank:v}));"
                 "let ordered=rows.toSorted((a,b)=>a.group-b.group);"
                 "sum=ordered[0].rank+ordered[15].rank+ordered[16].rank+ordered[63].rank;",
       /* Stable groups are 0,4,...,60 then 1,5,...,61 through 3,7,...,63. */
       .expected = 124,
       .iterations = 100,
       .warmup = 5,
       .bind_vector = 1},
      {.name = "Typed Record Pipeline",
       .script = "interface Cell<T>{readonly value:T;}"
                 "class Price implements Cell<number>{constructor(public readonly value:number){}}"
                 "type Row=Record<'base'|'fee',number>;let row:Row={base:40,fee:2};"
                 "let copied:Row=Object.fromEntries(Object.entries(row));"
                 "let values=Array.from(Object.values(copied),n=>new Price(n).value);"
                 "sum=values.reduce((total,n)=>total+n,0);",
       .expected = 42,
       .iterations = 1000,
       .warmup = 10},
      {.name = "Generator Iteration (1k yields)",
       .script = "function* items(n:number):Generator<number>{"
                 "for(let i=0;i<n;i++){yield i;}}"
                 "let sum:number=0;for(let x of items(1000))sum+=x;",
       .expected = 499500,
       .iterations = 100,
       .warmup = 5},
      {.name = "Getter and Setter Updates (1k writes)",
       .script = "class Counter{private n=0;get value():number{return this.n;}"
                 "set value(next:number){this.n=next;}}"
                 "let box=new Counter();for(let i=0;i<1000;i++){box.value++;}sum=box.value;",
       .expected = 1000,
       .iterations = 100,
       .warmup = 5},
      {.name = "Indexed Updates (10k writes)",
       .script = "let values=[0,0,0,0];for(let i=0;i<10000;i++){values[i%4]+=1;}"
                 "sum=values[0]+values[1]+values[2]+values[3];",
       .expected = 10000,
       .iterations = 100,
       .warmup = 5},
      {.name = "Generic Method (1k calls)",
       .script = "class Counter<T>{constructor(public value:T){}"
                 "read<U>(n:U):U{return n;}}"
                 "let box=new Counter<number>(1);sum=0;"
                 "for(let j=0;j<1000;j++){sum+=box.read<number>(j);}",
       .expected = 499500,
       .iterations = 100,
       .warmup = 5},
      {.name = "Generic Factory (100 instances)",
       .script = "class Box<T>{constructor(public value:T){}read():T{return this.value;}}"
                 "function wrap<T>(x:T):Box<T>{return new Box<T>(x);}"
                 "sum=0;for(let j=0;j<100;j++){sum+=wrap<number>(j).read();}",
       .expected = 4950,
       .iterations = 100,
       .warmup = 5},
      {.name = "Generator Expressions (1k resumes)",
       .script = "function* collect(n:number):Generator<number,number,number>{"
                 "let total=0;for(let i=0;i<n;i++){total+=(yield i);}return total;}"
                 "let it=collect(1000);let item=it.next();"
                 "for(let j=0;j<1000;j++){item=it.next(item.value);}sum=item.value;",
       .expected = 499500,
       .iterations = 100,
       .warmup = 5},
      {.name = "Type Operators Pipeline",
       .script = "type Quote<T=number>={readonly base:T;fee?:T};"
                 "type Edit<T>={-readonly [K in keyof T]-?:T[K]};"
                 "type Payload<T>=T extends {value:any}?T['value']:never;"
                 "type Reply={value:Quote}|{error:string};"
                 "let row:Edit<Payload<Reply>>={base:40,fee:2};"
                 "function add(tag:string,...values:number[]):number{return values[0]+values[1];}"
                 "let parts:Parameters<typeof add>=['total',row.base,row.fee];"
                 "let result:ReturnType<typeof add>=add(...parts);sum=result;",
       .expected = 42,
       .iterations = 1000,
       .warmup = 10},
      {.name = "Async Generator (64 yields)",
       .script = "async function* values():AsyncGenerator<number>{"
                 "for(let i=0;i<64;i++){yield i;}}"
                 "let sum:number=0;for await(const x of values()){sum+=x;}",
       .expected = 2016,
       .iterations = 100,
       .warmup = 5},
      {.name = "Batched Async Generator (8 x 8 yields)",
       .script = "async function* values():AsyncGenerator<number>{"
                 "for(let i=0;i<64;i++){yield i;}}"
                 "let sum:number=0;let it=values();"
                 "for(let k=0;k<8;k++){"
                 "let group=await Promise.all([it.next(),it.next(),it.next(),it.next(),"
                 "it.next(),it.next(),it.next(),it.next()]);"
                 "for(const item of group){if(!item.done)sum+=item.value;}}"
                 "if(!(await it.next()).done)throw 'incomplete';",
       .expected = 2016,
       .iterations = 100,
       .warmup = 5},
      {.name = "Async Function Loop (64 awaits)",
       .script = "async function compute(n:number):Promise<number>{"
                 "let acc=0;for(let i=0;i<n;i++){acc+=await Promise.resolve(i);}return acc;}"
                 "sum=await compute(64);",
       .expected = 2016,
       .iterations = 100,
       .warmup = 5},
      {.name = "Generic Key Projection (1k reads)",
       .script = "function read<T,K extends keyof T>(v:T,k:K):T[K]{return v[k];}"
                 "let row={amount:42};let sum:number=0;"
                 "for(let i=0;i<1000;i++){sum+=read(row,'amount');}",
       .expected = 42000,
       .iterations = 100,
       .warmup = 5},
      {.name = "Generic Callback Pipeline (128 inputs)",
       .script = "function present<T>(v:T|null):v is T{return v!=null;}"
                 "function amount<T>(row:T):T extends {value:infer V}?V:never{return row.value;}"
                 "let rows:({value:number}|null)[]=Array.from(data.slice(0,128),"
                 "v=>v%2==0?{value:v}:null);"
                 "let selected:number[]=rows.filter(present).map(amount);"
                 "sum=selected.reduce((s,n)=>s+n,0);",
       /* Even integers in [0,128) sum to 2 * (0 + ... + 63). */
       .expected = 4032,
       .iterations = 100,
       .warmup = 5,
       .bind_vector = 1},
      {.name = "Iterator Prefix (100 closes)",
       .script = "let closed=0;function* pair(){try{yield 40;yield 2;closed+=1000;}finally{closed++;}}"
                 "let sum:number=0;for(let i=0;i<100;i++){let [a,b]=pair();sum+=a+b;}sum+=closed;",
       .expected = 4300,
       .iterations = 100,
       .warmup = 5},
      {.name = "Generic Identity (1k calls)",
       .script = "function identity<T>(v:T):T{return v;}"
                 "let sum:number=0;for(let i=0;i<1000;i++){sum+=identity(i);}",
       .expected = 499500,
       .iterations = 100,
       .warmup = 5},
      {.name = "Generic Conditional (1k calls)",
       .script = "function identity<T>(v:T):T extends number?number:string{return v;}"
                 "let sum:number=0;for(let i=0;i<1000;i++){sum+=identity(i);}",
       .expected = 499500,
       .iterations = 100,
       .warmup = 5},
      {.name = "Recursive Records (128 walks)",
       .script = "interface Link{value:number;next?:Link;}"
                 "function total(node:Link):number{if(!node.next)return node.value;"
                 "return node.value+total(node.next);}"
                 "let root:Link={value:10,next:{value:12,next:{value:20}}};"
                 "let sum:number=0;for(let i=0;i<128;i++){sum+=total(root);}",
       .expected = 5376,
       .iterations = 100,
       .warmup = 5},
      {.name = "Promise Resolve (64 awaits)",
       .script = "let sum:number=0;for(let i=0;i<64;i++){sum+=await Promise.resolve(i);}",
       .expected = 2016,
       .iterations = 100,
       .warmup = 5},
      {.name = "Promise Construction (64 awaits)",
       .script = "let sum:number=0;for(let i=0;i<64;i++){"
                 "sum+=await new Promise<number>(resolve=>resolve(i));}",
       .expected = 2016,
       .iterations = 100,
       .warmup = 5},
      {.name = "Deferred Promise (64 settlements)",
       .script = "let sum:number=0;for(let i=0;i<64;i++){"
                 "let finish:any;let work=new Promise<number>(r=>{finish=r;});"
                 "finish(i);sum+=await work;}",
       .expected = 2016,
       .iterations = 100,
       .warmup = 5},
      {.name = "Promise Chain (64 callbacks)",
       .script = "function id(n:number):number{return n;}"
                 "let sum:number=0;for(let i=0;i<64;i++){sum+=await Promise.resolve(i).then(id);}",
       .expected = 2016,
       .iterations = 100,
       .warmup = 5},
      {.name = "Typed Promise Chain (64 callbacks)",
       .script = "function id<T>(n:T):T{return n;}"
                 "let sum:number=0;for(let i=0;i<64;i++){sum+=await Promise.resolve(i).then<number>(id);}",
       .expected = 2016,
       .iterations = 100,
       .warmup = 5},
      {.name = "Explicit Array Results (1k inputs)",
       .script = "let values:number[]=data;"
                 "sum=values.filter((x:number)=>x%2===0).map<number>((x:number)=>x+1)"
                 ".reduce<number>((s:number,x:number)=>s+x,0);",
       .expected = 250000,
       .iterations = 100,
       .warmup = 5,
       .bind_vector = 1},
      {.name = "Loop Binding Pair (10k iterations)",
       .script = "let sum:number=0;for(let i=0,j=9999;i<10000;i++,j--){sum+=i+j;}",
       .expected = 99990000,
       .iterations = 50,
       .warmup = 3},
      {.name = "Typed Session Reuse",
       .script = "function* readings():Generator<number>{yield 19;yield 21;}"
                 "function add(fee:number){return (v:number):number=>v+fee;}"
                 "function keep<T>(v:T):T{return v;}"
                 "let values=Array.from<number,number>(readings(),add(1));"
                 "let total=values.reduce<number>((s,v)=>s+v,0);"
                 "let finish:any,job=new Promise<number>(r=>{finish=r;});"
                 "let pending=job.then<number>(keep);finish(total);sum=await pending;",
       .expected = 42,
       .iterations = 10000,
       .warmup = 16,
       .check_retained_bytes = 1},
      {.name = "Declared Host Vector (1k inputs)",
       .script = "declare const data:number[];"
                 "sum=data.filter((x:number)=>x%2===0).map<number>((x:number)=>x+1)"
                 ".reduce<number>((s:number,x:number)=>s+x,0);",
       .expected = 250000,
       .iterations = 100,
       .warmup = 5,
       .bind_vector = 1},
  };

  int num_benchmarks = sizeof(benchmarks) / sizeof(benchmarks[0]);

  if (list_only) {
    for (int i = 0; i < num_benchmarks; i++) {
      printf("%s\n", benchmarks[i].name);
    }
    return 0;
  }

  int matched = 0;
  for (int i = 0; i < num_benchmarks; i++) {
    if (!text_matches_filter(benchmarks[i].name, filter)) continue;
    matched = 1;
    benchmark_t bench = scaled_benchmark(benchmarks[i], quick);
    if (iterations) bench.iterations = iterations;
    if (run_benchmark(&bench) != 0) return 1;
  }
  if (!matched) {
    fprintf(stderr, "No benchmark matches filter: %s\n", filter);
    return 1;
  }
  return 0;
}
