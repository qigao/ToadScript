#include "tinytest.h"
#include <toad/script.h>
#include <threads/threads.h>

static void wait_for_timers(toad_script_ctx_t *ctx) {
  for (int i = 0; i < 200 && toad_script_timer_active_count(ctx); ++i)
    sleep_ms(5);
}

suite("Toad Executor timers") {
  it("rejects the removed cron API") {
    toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_BARE);
    check_not_null(ctx);
    if (!ctx) return;
    check_not_equal(toad_script_run(ctx, "timer.cron(\"* * * * *\", () => 1);"), 0);
    check_equal(toad_script_timer_active_count(ctx), (size_t)0);
    toad_script_free(ctx);
  }

  it("fires after without a host coroutine context") {
    toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_BARE);
    check_not_null(ctx);
    if (!ctx) return;
    check_equal(toad_script_run(ctx, "timer.after(10, () => { fired = 1; });"), 0);
    wait_for_timers(ctx);
    check_equal(toad_script_timer_active_count(ctx), (size_t)0);
    toad_script_free(ctx);
  }

  it("cancels an interval") {
    toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_BARE);
    check_not_null(ctx);
    if (!ctx) return;
    check_equal(
        toad_script_run(ctx, "id = timer.every(1000, () => 1); timer.cancel(id);"),
        0);
    wait_for_timers(ctx);
    check_equal(toad_script_timer_active_count(ctx), (size_t)0);
    toad_script_free(ctx);
  }

  it("serializes host runs and memory stats against active interval timers") {
    toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_BARE);
    toad_script_memory_stats_t stats;
    check_not_null(ctx);
    if (!ctx) return;
    check_equal(
        toad_script_run(
            ctx,
            "ticks = 0;"
            "tid = timer.every(5, () => { ticks = ticks + 1; f = (x) => x + ticks; return list(ticks); });"),
        0);
    for (int i = 0; i < 20; ++i) {
      check_equal(toad_script_run(ctx, "host_step = ticks + 1;"), 0);
      check_equal(toad_script_get_memory_stats(ctx, &stats), 0);
      check_true(stats.context_bytes > 0);
      sleep_ms(2);
    }
    check_equal(toad_script_set_timer_capacity(ctx, 8), -1);
    check_equal(toad_script_run(ctx, "timer.cancel(tid);"), 0);
    wait_for_timers(ctx);
    check_equal(toad_script_timer_active_count(ctx), (size_t)0);
    check_equal(toad_script_set_timer_capacity(ctx, 8), 0);
    toad_script_free(ctx);
  }

  it("handles rapid cancel and reschedule without slot corruption") {
    toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_BARE);
    check_not_null(ctx);
    if (!ctx) return;
    check_equal(toad_script_set_timer_capacity(ctx, 4), 0);
    for (int i = 0; i < 12; ++i) {
      check_equal(
          toad_script_run(ctx, "id = timer.every(500, () => 1); timer.cancel(id);"),
          0);
      wait_for_timers(ctx);
      check_equal(toad_script_timer_active_count(ctx), (size_t)0);
    }
    toad_script_free(ctx);
  }

  it("rejects a double value at the uint64 exclusive limit") {
    toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_BARE);
    check_not_null(ctx);
    if (!ctx) return;
    check_not_equal(toad_script_run(
                        ctx,
                        "timer.after(18446744073709551616.0, () => 1);"),
                    0);
    check_equal(toad_script_timer_active_count(ctx), (size_t)0);
    toad_script_free(ctx);
  }
}
