#include "tinytest.h"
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
