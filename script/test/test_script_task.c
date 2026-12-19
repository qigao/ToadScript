#include "tinytest.h"
#include <stdio.h>
#include <toad/script.h>
#include <threads/threads.h>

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
                         "id = task.spawn(() => { task.sleep(10); return 7; });"),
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
            "child = task.spawn(() => { task.sleep(15); return list(10, 20, 30); });"
            "parent = task.spawn(() => { vals = task.join(child); return vals.length(); });"),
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
            "slow = task.spawn(() => { task.sleep(2000); return 1; });"
            "waiter = task.spawn(() => { return task.join(slow); });"),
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
        "answer=await new Promise<number>(async resolve=>{task.yield();resolve(42);});");
    check_not_null(plan);
    for (int i = 0; i < 128; ++i) check_equal(toad_script_exec(ctx, plan), 0);
    toad_script_compiled_free(plan);
    check_equal(toad_script_get_num(ctx, "answer"), 42.0);
    check_equal(toad_script_run(ctx,
        "try{await new Promise(async r=>{task.yield();throw {code:42};});}catch(e){code=e.code;}"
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
                    "id = task.spawn(() => {"
                    "  task.sleep(18446744073709551616.0);"
                    "  return 1;"
                    "});"),
                0);
    wait_for_tasks(ctx);
    check_equal(toad_script_task_active_count(ctx), (size_t)0);
    check_true(toad_script_task_failed_count(ctx) >= (size_t)1);
    toad_script_free(ctx);
  }
}
