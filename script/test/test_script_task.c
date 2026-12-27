#include "tinytest.h"
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <toad/module.h>
#include <toad/script.h>
#include <threads/threads.h>

typedef struct {
  toad_script_promise_t *promise;
  int mode; /* 0 = resolve, 1 = reject, 2 = abandon */
  double value;
  uint32_t delay_ms;
  atomic_int *cleaned_up;
} ext_promise_job_t;

typedef struct {
  double value;
  atomic_int *cleaned_up;
} ext_promise_payload_t;

typedef struct {
  atomic_int cancelled;
  atomic_uint_least64_t last_tag;
  atomic_int cleaned_up;
  sync_thread_t thread;
  int has_thread;
} ext_promise_bridge_state_t;

static void ext_promise_cleanup(void *user_data) {
  ext_promise_payload_t *payload = (ext_promise_payload_t *)user_data;
  if (!payload) return;
  if (payload->cleaned_up) atomic_fetch_add(payload->cleaned_up, 1);
  free(payload);
}

static int ext_promise_build_value(toad_env_t *env, void *user_data,
                                   toad_value_t *out_value) {
  (void)env;
  ext_promise_payload_t *payload = (ext_promise_payload_t *)user_data;
  if (!payload || !out_value) return -1;
  *out_value = toad_val_num(payload->value);
  return 0;
}

static void ext_promise_on_cancel(void *user_data, uint64_t cancel_tag) {
  ext_promise_bridge_state_t *st = (ext_promise_bridge_state_t *)user_data;
  if (!st) return;
  atomic_store(&st->last_tag, cancel_tag);
  atomic_fetch_add(&st->cancelled, 1);
}

static void ext_promise_worker(void *arg) {
  ext_promise_job_t *job = (ext_promise_job_t *)arg;
  if (job->delay_ms > 0) sleep_ms(job->delay_ms);
  if (job->mode == 0) {
    ext_promise_payload_t *payload =
        (ext_promise_payload_t *)calloc(1, sizeof(*payload));
    if (payload) {
      payload->value = job->value;
      payload->cleaned_up = job->cleaned_up;
      toad_script_promise_resolve(job->promise, ext_promise_build_value,
                                  ext_promise_cleanup, payload);
    } else {
      toad_script_promise_reject(job->promise, "oom");
    }
  } else if (job->mode == 1) {
    toad_script_promise_reject(job->promise, "native bridge rejected");
  } else {
    toad_script_promise_abandon(job->promise);
  }
  free(job);
}

static double ext_arg_num(const toad_value_t *v) {
  if (!v) return 0.0;
  if (v->type == TOAD_VAL_INTEGER) return (double)v->data.integer;
  if (v->type == TOAD_VAL_NUMBER) return v->data.number;
  return 0.0;
}

static toad_value_t native_ext_promise(size_t arg_count, toad_value_t *args,
                                       toad_env_t *env, void *user_data) {
  ext_promise_bridge_state_t *st = (ext_promise_bridge_state_t *)user_data;
  int mode = (arg_count >= 1) ? (int)ext_arg_num(&args[0]) : 0;
  double val = (arg_count >= 2) ? ext_arg_num(&args[1]) : 0.0;
  uint32_t delay_ms = (arg_count >= 3) ? (uint32_t)ext_arg_num(&args[2]) : 5u;
  uint64_t tag = (arg_count >= 4) ? (uint64_t)ext_arg_num(&args[3]) : 77u;

  toad_script_promise_t *promise = NULL;
  toad_value_t handle = {0};
  if (toad_script_promise_create(env, ext_promise_on_cancel, st, tag,
                                 &promise, &handle) != 0) {
    return (toad_value_t){.type = TOAD_VAL_NULL};
  }

  ext_promise_job_t *job = (ext_promise_job_t *)calloc(1, sizeof(*job));
  if (!job) {
    toad_script_promise_abandon(promise);
    toad_value_destroy(&handle);
    return (toad_value_t){.type = TOAD_VAL_NULL};
  }
  job->promise = promise;
  job->mode = mode;
  job->value = val;
  job->delay_ms = delay_ms;
  job->cleaned_up = st ? &st->cleaned_up : NULL;

  if (st && st->has_thread) {
    sync_thread_join(&st->thread);
    st->has_thread = 0;
  }
  sync_thread_t th;
  if (sync_thread_create(&th, ext_promise_worker, job) != 0) {
    free(job);
    toad_script_promise_abandon(promise);
    toad_value_destroy(&handle);
    return (toad_value_t){.type = TOAD_VAL_NULL};
  }
  if (st) {
    st->thread = th;
    st->has_thread = 1;
  } else {
    sync_thread_destroy(&th);
  }
  return handle;
}

static void wait_for_tasks(toad_script_ctx_t *ctx) {
  /* ASan/UBSan builds can spend several seconds in the deliberately
   * allocation-heavy quota case; keep the wait bounded without making the
   * normal scheduler timing part of the assertion. */
  for (int i = 0; i < 2000 && toad_script_task_active_count(ctx); ++i)
    sleep_ms(5);
}

suite("Toad Executor tasks") {
  it("runs without a host coroutine context") {
    toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_BARE);
    check_not_null(ctx);
    if (!ctx) return;
    check_equal(
        toad_script_run(ctx,
                         "id = task.spawn(async () => { await task.sleep(10); return 7; });"),
        0);
    wait_for_tasks(ctx);
    check_equal(toad_script_task_active_count(ctx), (size_t)0);
    toad_script_free(ctx);
  }

  it("wakes join waiters via event completion and releases container results") {
    toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_BARE);
    check_not_null(ctx);
    if (!ctx) return;
    check_equal(
        toad_script_run(
            ctx,
            "child = task.spawn(async () => { await task.sleep(15); return list(10, 20, 30); });"
            "parent = task.spawn(async () => { vals = await task.join(child); return vals.length(); });"),
        0);
    wait_for_tasks(ctx);
    check_equal(toad_script_task_active_count(ctx), (size_t)0);
    check_equal(toad_script_run(
                    ctx,
                    "joined = task.result(parent);"
                    "rel1 = task.release(parent);"
                    "rel2 = task.release(child);"),
                0);
    check_equal((int)toad_script_get_num(ctx, "joined"), 3);
    check_equal((int)toad_script_get_num(ctx, "rel1"), 1);
    check_equal((int)toad_script_get_num(ctx, "rel2"), 1);
    toad_script_free(ctx);
  }

  it("propagates cancellation to join waiters and rejects invalid capacity changes") {
    toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_BARE);
    check_not_null(ctx);
    if (!ctx) return;
    check_equal(
        toad_script_run(
            ctx,
            "slow = task.spawn(async () => { await task.sleep(2000); return 1; });"
            "waiter = task.spawn(async () => { return await task.join(slow); });"),
        0);
    check_equal(toad_script_set_task_capacity(ctx, 16), -1);
    check_equal(toad_script_run(ctx, "cancelled = task.cancel(slow);"), 0);
    wait_for_tasks(ctx);
    check_equal(toad_script_task_active_count(ctx), (size_t)0);
    check_true(toad_script_task_failed_count(ctx) >= (size_t)1);
    check_equal(toad_script_set_task_capacity(ctx, 300), 0);
    toad_script_free(ctx);
  }

  it("reclaims private async Promise executors and forwards errors before settlement") {
    toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_BARE);
    check_not_null(ctx);
    if (!ctx) return;
    check_equal(toad_script_set_task_capacity(ctx, 4), 0);
    toad_script_compiled_t *plan = toad_script_compile(ctx,
        "answer=await new Promise<number>(async resolve=>{await task.yield();resolve(42);});");
    check_not_null(plan);
    for (int i = 0; i < 128; ++i) check_equal(toad_script_exec(ctx, plan), 0);
    toad_script_compiled_free(plan);
    check_equal(toad_script_get_num(ctx, "answer"), 42.0);
    check_equal(toad_script_run(ctx,
        "try{await new Promise(async r=>{await task.yield();throw {code:42};});}catch(e){code=e.code;}"
        "first=await new Promise<number>(async r=>{r(42);throw 'ignored';});"
        "class Source{async send(r){let n=await Promise.resolve(40);r(n+2);}}"
        "let source=new Source();bound=await new Promise<number>(source.send);"), 0);
    wait_for_tasks(ctx);
    check_equal(toad_script_get_num(ctx, "code"), 42.0);
    check_equal(toad_script_get_num(ctx, "first"), 42.0);
    check_equal(toad_script_get_num(ctx, "bound"), 42.0);
    check_equal(toad_script_task_active_count(ctx), (size_t)0);
    check_equal(toad_script_task_failed_count(ctx), (size_t)0);
    toad_script_memory_stats_t stats;
    check_equal(toad_script_get_memory_stats(ctx, &stats), 0);
    check_equal(stats.task_bytes, (size_t)0);
    check_equal(toad_script_set_task_capacity(ctx, 1), 0);
    toad_script_free(ctx);
  }

  it("retains concrete continuation types after freeing the submitting plan") {
    toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_BARE);
    check_not_null(ctx);
    if (!ctx) return;
    check_equal(toad_script_set_task_capacity(ctx, 5), 0);
    toad_script_compiled_t *plan = toad_script_compile(ctx,
        "type Row={amount:number;next?:Row};"
        "function keep<T>(x:T):T{return x;}"
        "let finish:any,fail:any,wrong:any=v=>Promise.resolve({amount:'bad'});"
        "let input=new Promise<Row>(r=>{finish=r;});"
        "let other=new Promise<number>((r,j)=>{fail=j;});"
        "saved=input.then<Row>(keep);recovered=other.then<number,Row>(n=>n,wrong);");
    check_not_null(plan);
    check_equal(toad_script_exec(ctx, plan), 0);
    toad_script_compiled_free(plan);
    check_equal(toad_script_run(ctx,
        "finish({amount:40,next:{amount:2}});fail(0);"
        "let value=await saved;answer=value.amount+value.next.amount;"
        "try{await recovered;}catch(err){failure=err;}"), 0);
    check_equal(toad_script_get_num(ctx, "answer"), 42.0);
    check_contains(toad_script_get_str(ctx, "failure"), "amount expects 'number'");
    wait_for_tasks(ctx);
    check_equal(toad_script_task_active_count(ctx), (size_t)0);
    toad_script_memory_stats_t stats;
    check_equal(toad_script_get_memory_stats(ctx, &stats), 0);
    check_equal(stats.task_bytes, (size_t)0);
    toad_script_free(ctx);
  }

  it("keeps nested constructor contracts independent after their plan is released") {
    toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_BARE);
    check_not_null(ctx);
    if (!ctx) return;
    check_equal(toad_script_set_task_capacity(ctx, 4), 0);
    toad_script_compiled_t *plan = toad_script_compile(ctx,
        "type Row={amount:number;next?:Row};"
        "let inside:any,complete:any,bad:any;"
        "function delayed<T>():Promise<T>{return new Promise<T>(r=>{"
        "complete=r;inside=new Promise<string>(s=>s('nested'));});}"
        "outer=delayed<Row>();wrong=new Promise<Row>(r=>{bad=r;});");
    check_not_null(plan);
    check_equal(toad_script_exec(ctx, plan), 0);
    toad_script_compiled_free(plan);
    int rc = toad_script_run(ctx,
        "label=await inside;complete({amount:40,next:{amount:2}});"
        "bad(Promise.resolve({amount:40,next:{amount:'bad'}}));"
        "let row=await outer;answer=row.amount+row.next.amount;"
        "try{await wrong;}catch(e){reason=e;}");
    if (rc) fprintf(stderr, "Nested constructors: %s\n", toad_script_get_error(ctx));
    check_equal(rc, 0);
    check_equal(toad_script_get_str(ctx, "label"), "nested");
    check_equal(toad_script_get_num(ctx, "answer"), 42.0);
    check_contains(toad_script_get_str(ctx, "reason"), "amount expects 'number'");
    wait_for_tasks(ctx);
    check_equal(toad_script_task_active_count(ctx), (size_t)0);
    toad_script_memory_stats_t stats;
    check_equal(toad_script_get_memory_stats(ctx, &stats), 0);
    check_equal(stats.task_bytes, (size_t)0);
    toad_script_free(ctx);
  }

  it("refuses oversized contracts before invoking an executor or claiming a source") {
    toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_BARE);
    check_not_null(ctx);
    if (!ctx) return;
    toad_script_memory_policy_t policy;
    check_equal(toad_script_memory_policy_init(TOAD_SCRIPT_MEMORY_SANDBOX, &policy), 0);
    policy.max_external_value_bytes = 64U * 1024U;
    policy.max_task_bytes = 96U * 1024U;
    policy.max_context_bytes = 4U * 1024U * 1024U;
    check_equal(toad_script_set_memory_policy(ctx, &policy), 0);
    check_equal(toad_script_set_task_capacity(ctx, 2), 0);
    /* Ten tuple doublings must fit the program but not a 96 KiB task. */
    int rc = toad_script_run(ctx,
        "type Pair<T>=[T,T];type Big=Pair<Pair<Pair<Pair<Pair<Pair<Pair<Pair<Pair<Pair<number>>>>>>>>>>;"
        "let input=Promise.resolve(42),callback:any=x=>x,calls=0;"
        "try{new Promise<Big>(r=>{calls++;});}catch(err){constructorError=err;}"
        "try{input.then<Big>(callback);}catch(err){failure=err;}"
        "answer=await input;fresh=await new Promise<number>(r=>r(42)).then<number>(x=>x);");
    if (rc) fprintf(stderr, "Promise type quota: %s\n", toad_script_get_error(ctx));
    check_equal(rc, 0);
    check_equal(toad_script_get_num(ctx, "calls"), 0.0);
    check_contains(toad_script_get_str(ctx, "constructorError"), "result type exceeds task memory quota");
    check_contains(toad_script_get_str(ctx, "failure"), "callback types exceed task memory quota");
    check_equal(toad_script_get_num(ctx, "answer"), 42.0);
    check_equal(toad_script_get_num(ctx, "fresh"), 42.0);
    wait_for_tasks(ctx);
    check_equal(toad_script_task_active_count(ctx), (size_t)0);
    toad_script_free(ctx);
  }

  it("rejects over-budget delayed settlements and returns their slot to the registry") {
    toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_BARE);
    check_not_null(ctx);
    if (!ctx) return;
    toad_script_memory_policy_t policy;
    check_equal(toad_script_memory_policy_init(TOAD_SCRIPT_MEMORY_SANDBOX, &policy), 0);
    policy.max_external_value_bytes = 64U * 1024U;
    policy.max_task_bytes = 96U * 1024U;
    policy.max_context_bytes = 4U * 1024U * 1024U;
    check_equal(toad_script_set_memory_policy(ctx, &policy), 0);
    check_equal(toad_script_set_task_capacity(ctx, 1), 0);
    check_equal(toad_script_run(ctx,
        "let deliver:any;let p=new Promise(resolve=>{deliver=resolve;});"
        "let items=list();for(let i=0;i<512;i++){items.push(repeat('z',256));}"
        "deliver(items);try{await p;}catch(e){failure=e;}"
        "answer=await new Promise(r=>r(42));"), 0);
    check_contains(toad_script_get_str(ctx, "failure"), "quota");
    check_equal(toad_script_get_num(ctx, "answer"), 42.0);
    check_equal(toad_script_task_active_count(ctx), (size_t)0);
    toad_script_memory_stats_t stats;
    check_equal(toad_script_get_memory_stats(ctx, &stats), 0);
    check_equal(stats.task_bytes, (size_t)0);
    toad_script_free(ctx);
  }

  it("does not invoke an executor on failed admission and closes uncollected dependencies") {
    toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_BARE);
    check_not_null(ctx);
    if (!ctx) return;
    check_equal(toad_script_set_task_capacity(ctx, 1), 0);
    check_equal(toad_script_run(ctx, "calls=0;p=new Promise(()=>{});"), 0);
    check_not_equal(toad_script_run(ctx, "new Promise(r=>{calls++;r(1);});"), 0);
    check_contains(toad_script_get_error(ctx), "capacity");
    check_equal(toad_script_get_num(ctx, "calls"), 0.0);
    check_equal(toad_script_run(ctx, "task.cancel(p);try{await p;}catch(e){cancelled=e;}"), 0);
    check_contains(toad_script_get_str(ctx, "cancelled"), "cancelled");
    check_equal(toad_script_set_task_capacity(ctx, 4), 0);
    check_equal(toad_script_run(ctx,
        "let pending=new Promise(()=>{});let adopt=new Promise(r=>r(pending));"
        "let chain=adopt.then(x=>x);let batch=Promise.allSettled([chain]);"), 0);
    toad_script_free(ctx);
  }

  it("enforces max_task_bytes on container-heavy task results") {
    toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_BARE);
    toad_script_memory_policy_t policy;
    check_not_null(ctx);
    if (!ctx) return;
    check_equal(toad_script_memory_policy_init(TOAD_SCRIPT_MEMORY_SANDBOX, &policy), 0);
    policy.max_external_value_bytes = 64U * 1024U;
    policy.max_task_bytes = 96U * 1024U;
    policy.max_context_bytes = 4U * 1024U * 1024U;
    check_equal(toad_script_set_memory_policy(ctx, &policy), 0);
    check_equal(
        toad_script_run(
            ctx,
            "id = task.spawn(() => {"
            "  items = list();"
            "  for (i = 0; i < 600; i = i + 1) {"
            "    items.push(map { payload: repeat(\"z\", 256) });"
            "  }"
            "  return items;"
            "});"),
        0);
    wait_for_tasks(ctx);
    check_equal(toad_script_task_active_count(ctx), (size_t)0);
    check_equal(toad_script_task_failed_count(ctx), (size_t)1);
    toad_script_memory_stats_t stats;
    check_equal(toad_script_get_memory_stats(ctx, &stats), 0);
    check_greater(stats.task_bytes, policy.max_task_bytes);
    check_equal(toad_script_run(ctx, "released = task.release(id);"), 0);
    check_equal(toad_script_get_num(ctx, "released"), 1.0);
    check_equal(toad_script_get_memory_stats(ctx, &stats), 0);
    check_equal(stats.task_bytes, (size_t)0);
    check_equal(toad_script_task_failed_count(ctx), (size_t)0);
    toad_script_free(ctx);
  }

  it("rejects a double value at the uint64 exclusive limit") {
    toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_BARE);
    check_not_null(ctx);
    if (!ctx) return;
    check_equal(toad_script_run(
                    ctx,
                    "id = task.spawn(async () => {"
                    "  await task.sleep(18446744073709551616.0);"
                    "  return 1;"
                    "});"),
                0);
    wait_for_tasks(ctx);
    check_equal(toad_script_task_active_count(ctx), (size_t)0);
    check_true(toad_script_task_failed_count(ctx) >= (size_t)1);
    toad_script_free(ctx);
  }

  it("preserves deferred combinator microtask order, cancellation, and host flush") {
    toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_BARE);
    check_not_null(ctx);
    if (!ctx) return;
    check_equal(
        toad_script_run(
            ctx,
            "ran = 0; log = 0;"
            "p1 = Promise.resolve(1).then(x => { ran = ran + 1; log = log * 10 + x; return x; });"
            "before_await = ran;"
            "p2 = Promise.resolve(2).then(x => { ran = ran + 1; log = log * 10 + x; return x + 10; });"
            "v2 = await p2;"
            "after_p2_log = log;"
            "v1 = await p1;"
            "cancel_ready = Promise.resolve(9).then(x => { ran = ran + 100; return x; });"
            "cancelled_ready = task.cancel(cancel_ready);"
            "ready_err = 0;"
            "try { await cancel_ready; } catch (e) { ready_err = 1; }"
            "let finish = null;"
            "pending = new Promise(r => { finish = r; });"
            "chained = pending.then(x => { ran = ran + 100; return x; });"
            "cancelled_wait = task.cancel(chained);"
            "finish(7);"
            "wait_err = 0;"
            "try { await chained; } catch (e) { wait_err = 1; }"
            "bg = 0;"
            "bg_promise = Promise.resolve(5).then(x => { bg = x; return x; });"),
        0);
    check_equal(toad_script_get_num(ctx, "before_await"), 0.0);
    check_equal(toad_script_get_num(ctx, "v2"), 12.0);
    check_equal(toad_script_get_num(ctx, "after_p2_log"), 12.0);
    check_equal(toad_script_get_num(ctx, "v1"), 1.0);
    check_equal(toad_script_get_num(ctx, "ran"), 2.0);
    check_equal(toad_script_get_num(ctx, "cancelled_ready"), 1.0);
    check_equal(toad_script_get_num(ctx, "ready_err"), 1.0);
    check_equal(toad_script_get_num(ctx, "cancelled_wait"), 1.0);
    check_equal(toad_script_get_num(ctx, "wait_err"), 1.0);
    wait_for_tasks(ctx);
    check_equal(toad_script_task_active_count(ctx), (size_t)0);
    check_equal(toad_script_get_num(ctx, "bg"), 5.0);
    toad_script_free(ctx);
  }

  it("preserves escaped zero-alloc Promise resolvers across separate runs") {
    toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_BARE);
    check_not_null(ctx);
    if (!ctx) return;
    check_equal(
        toad_script_run(
            ctx,
            "let res_fn = null; let rej_fn = null;"
            "p_ok = new Promise((r, j) => { res_fn = r; });"
            "p_err = new Promise((r, j) => { rej_fn = j; });"
            "p_empty = new Promise(r => { r(); });"
            "is_fn = typeof(res_fn) == 'function' && typeof(rej_fn) == 'function';"),
        0);
    check_equal(
        toad_script_run(
            ctx,
            "res_fn(42); rej_fn('boom');"
            "ok_val = await p_ok;"
            "empty_is_null = (await p_empty) == null;"
            "err_caught = 0;"
            "try { await p_err; } catch (e) { err_caught = e == 'boom'; }"),
        0);
    check_equal(toad_script_get_num(ctx, "is_fn"), 1.0);
    check_equal(toad_script_get_num(ctx, "ok_val"), 42.0);
    check_equal(toad_script_get_num(ctx, "empty_is_null"), 1.0);
    check_equal(toad_script_get_num(ctx, "err_caught"), 1.0);
    toad_script_free(ctx);
  }

  it("rejects self-await and task errors inside inline continuations and distinguishes settlers") {
    toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_BARE);
    check_not_null(ctx);
    if (!ctx) return;
    check_equal(
        toad_script_run(
            ctx,
            "class Box { constructor(v) { this.v = v; } }"
            "let eq1 = 0; let eq2 = 0; let eq3 = 0; let r1 = null; let r2 = null;"
            "let pa = new Promise((res, rej) => { eq1 = (res === rej) ? 1 : 0; eq3 = (res === res) ? 1 : 0; r1 = res; res(1); });"
            "let pb = new Promise((res, rej) => { r2 = res; res(2); });"
            "eq2 = (r1 === r2) ? 1 : 0;"
            "await pa; await pb;"
            "let p1 = null;"
            "p1 = Promise.resolve(1).then(() => p1);"
            "let p2 = Promise.resolve(2).then(() => 2);"
            "v2 = await p2;"
            "self_err = 0;"
            "try { await p1; } catch (e) { self_err = 1; }"
            "task_err = 0;"
            "try { await Promise.resolve(1).then(() => task.status(0)); } catch (e) { task_err = 1; }"
            "let p3 = Promise.resolve(1).then(x => x + 1);"
            "mid_eq = (new Box(40) === await p3) ? 1 : 0;"
            "after_ok = 1;"),
        0);
    check_equal(toad_script_get_num(ctx, "eq1"), 0.0);
    check_equal(toad_script_get_num(ctx, "eq2"), 0.0);
    check_equal(toad_script_get_num(ctx, "eq3"), 1.0);
    check_equal(toad_script_get_num(ctx, "v2"), 2.0);
    check_equal(toad_script_get_num(ctx, "self_err"), 1.0);
    check_equal(toad_script_get_num(ctx, "task_err"), 1.0);
    check_equal(toad_script_get_num(ctx, "mid_eq"), 0.0);
    check_equal(toad_script_get_num(ctx, "after_ok"), 1.0);
    toad_script_free(ctx);
  }

  it("supports top-level Promise-returning task.sleep, task.yield, and task.join") {
    toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_BARE);
    check_not_null(ctx);
    if (!ctx) return;
    check_equal(
        toad_script_run(
            ctx,
            "await task.yield();"
            "await task.sleep(2);"
            "from_then = await task.sleep(1).then(() => 40);"
            "race_win = await Promise.race([task.sleep(2000), Promise.resolve(2)]);"
            "slp = task.sleep(2000);"
            "slp_cancelled = task.cancel(slp);"
            "slp_err = 0;"
            "try { await slp; } catch (e) { slp_err = 1; }"
            "bg_id = task.spawn(async () => { await task.yield(); return 42; });"
            "joined_val = await task.join(bg_id);"
            "rel = task.release(bg_id);"),
        0);
    check_equal(toad_script_get_num(ctx, "from_then"), 40.0);
    check_equal(toad_script_get_num(ctx, "race_win"), 2.0);
    check_equal(toad_script_get_num(ctx, "slp_cancelled"), 1.0);
    check_equal(toad_script_get_num(ctx, "slp_err"), 1.0);
    check_equal(toad_script_get_num(ctx, "joined_val"), 42.0);
    check_equal(toad_script_get_num(ctx, "rel"), 1.0);
    wait_for_tasks(ctx);
    check_equal(toad_script_task_active_count(ctx), (size_t)0);
    toad_script_free(ctx);
  }

  it("preserves closure, async, throw, and generator-reject semantics for non-escaping Promise executors") {
    toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_BARE);
    check_not_null(ctx);
    if (!ctx) return;
    check_equal(
        toad_script_run(
            ctx,
            "let fns = [];"
            "let sum = 0;"
            "for (let i = 0; i < 4; i++) {"
            "  sum += await new Promise<number>(resolve => { fns.push(() => i); resolve(i); });"
            "}"
            "let captured = fns[0]() * 1000 + fns[1]() * 100 + fns[2]() * 10 + fns[3]();"
            "let finish: any;"
            "let deferred = new Promise<number>(r => { finish = r; });"
            "finish(42);"
            "let def_val = await deferred;"
            "let async_val = await new Promise<number>(async r => { await task.yield(); r(99); });"
            "let caught_sync = 0;"
            "try { await new Promise(() => { throw 7; }); } catch (e) { caught_sync = e; }"
            "class Holder { value = 12; make(): Promise<number> { return new Promise<number>(r => r(this.value)); } }"
            "let this_val = await new Holder().make();"),
        0);
    check_equal(toad_script_get_num(ctx, "sum"), 6.0);
    check_equal(toad_script_get_num(ctx, "captured"), 123.0);
    check_equal(toad_script_get_num(ctx, "def_val"), 42.0);
    check_equal(toad_script_get_num(ctx, "async_val"), 99.0);
    check_equal(toad_script_get_num(ctx, "caught_sync"), 7.0);
    check_equal(toad_script_get_num(ctx, "this_val"), 12.0);
    check_equal(toad_script_run(ctx, "new Promise(function*(r) { yield 1; });"), -1);
    wait_for_tasks(ctx);
    check_equal(toad_script_task_active_count(ctx), (size_t)0);
    toad_script_free(ctx);
  }

  it("supports external native Promise bridge resolve, reject, abandon, cancel, and teardown") {
    toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_BARE);
    check_not_null(ctx);
    if (!ctx) return;

    ext_promise_bridge_state_t st = {0};
    atomic_init(&st.cancelled, 0);
    atomic_init(&st.last_tag, 0);
    atomic_init(&st.cleaned_up, 0);
    toad_script_bind_func(ctx, "ext_promise", native_ext_promise, &st);

    /* 1. Background resolve materializes value on event loop thread and invokes cleanup */
    check_equal(
        toad_script_run(ctx,
            "res_val = await ext_promise(0, 123, 5, 11);"
            "rej_msg = '';"
            "try { await ext_promise(1, 0, 5, 12); } catch (e) { rej_msg = e; }"
            "ab_err = 0;"
            "try { await ext_promise(2, 0, 5, 13); } catch (e) { ab_err = 1; }"),
        0);
    check_equal(toad_script_get_num(ctx, "res_val"), 123.0);
    check_contains(toad_script_get_str(ctx, "rej_msg"), "native bridge rejected");
    check_equal(toad_script_get_num(ctx, "ab_err"), 1.0);
    check_equal(atomic_load(&st.cleaned_up), 1);

    /* 2. task.cancel triggers on_cancel with the exact cancel_tag */
    check_equal(
        toad_script_run(ctx,
            "p_slow = ext_promise(0, 999, 80, 4242);"
            "c_ok = task.cancel(p_slow);"
            "c_err = 0;"
            "try { await p_slow; } catch (e) { c_err = 1; }"),
        0);
    check_equal(toad_script_get_num(ctx, "c_ok"), 1.0);
    check_equal(toad_script_get_num(ctx, "c_err"), 1.0);
    check_equal(atomic_load(&st.cancelled), 1);
    check_equal(atomic_load(&st.last_tag), (uint64_t)4242);

    if (st.has_thread) {
      sync_thread_join(&st.thread);
      st.has_thread = 0;
    }
    /* Late resolve after cancel still cleans up its payload without leaking */
    check_equal(atomic_load(&st.cleaned_up), 2);

    /* 3. Mid-flight toad_script_free cancels live external Promise cleanly */
    check_equal(
        toad_script_run(ctx, "p_dangling = ext_promise(0, 55, 60, 9001);"),
        0);
    toad_script_free(ctx);

    check_equal(atomic_load(&st.cancelled), 2);
    check_equal(atomic_load(&st.last_tag), (uint64_t)9001);
    if (st.has_thread) {
      sync_thread_join(&st.thread);
      st.has_thread = 0;
    }
    check_equal(atomic_load(&st.cleaned_up), 3);
  }
}
