#include "tinytest.h"
#include "../src/host/internal.h"
#include "../src/worker_pool.h"
#include "core/clock.h"
#include "threads/threads.h"
#include <toad/engine.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const ts_worker_pool_config_t default_config = {
  .workers = 2, .capacity = 4, .max_payload_bytes = 8192, .max_value_nodes = 64, .max_value_depth = 8,
};
static const char sum_source[] = "function add(a, b) { return a + b; } export(\"add\");";

static toad_script_value_view_t number(double value) {
  toad_script_value_view_t view = {.kind = TOAD_SCRIPT_VALUE_NUMBER};
  view.as.number = value;
  return view;
}

static ts_worker_request_t sum_request(const toad_script_value_view_t *arguments,
                                       toad_script_execution_mode_t mode) {
  ts_worker_request_t request = {
    {sum_source, sizeof(sum_source) - 1}, {"add", 3}, {arguments, 2}, mode,
  };
  return request;
}

static int interrupt_on_poll(void *data) {
  unsigned *remaining = data;
  if (*remaining) --*remaining;
  return *remaining == 0;
}

typedef struct {
  ts_worker_pool_t *pool;
  size_t base;
  toad_script_status_t status;
  double sum;
} producer_t;

static void run_producer(void *argument) {
  producer_t *producer = argument;
  for (int i = 0; i < 4; ++i) {
    toad_script_value_view_t args[] = {number((double)producer->base), number(i)};
    ts_worker_request_t request = sum_request(args, i % 2 == 0 ?
                                              TOAD_SCRIPT_EXEC_INTERPRETER : TOAD_SCRIPT_EXEC_JIT);
    ts_worker_handle_t handle;
    producer->status = ts_worker_submit(producer->pool, &request, &handle);
    if (producer->status != TOAD_SCRIPT_STATUS_OK) return;
    ts_worker_result_t result = {0};
    producer->status = ts_worker_join(producer->pool, handle, &result);
    if (producer->status == TOAD_SCRIPT_STATUS_OK)
      producer->status = result.status;
    toad_script_value_view_t value;
    if (producer->status == TOAD_SCRIPT_STATUS_OK)
      producer->status = ts_worker_result_get_value(&result, &value);
    if (producer->status == TOAD_SCRIPT_STATUS_OK && value.kind == TOAD_SCRIPT_VALUE_NUMBER)
      producer->sum += value.as.number;
    else if (producer->status == TOAD_SCRIPT_STATUS_OK)
      producer->status = TOAD_SCRIPT_STATUS_VALIDATION_ERROR;
    ts_worker_result_dispose(&result);
    if (producer->status != TOAD_SCRIPT_STATUS_OK) return;
  }
}

suite("Script Worker pool") {
  static ts_worker_pool_t *pool;
  static ts_worker_result_t result;
  static toad_script_ctx_t *ctx;
  static toad_script_result_t *host_result;
  static toad_script_module_t *module;
  static char *module_path;
  static toad_node_t *first_ast;
  static toad_node_t *second_ast;

  after_each() {
    ts_worker_result_dispose(&result);
    ts_worker_pool_destroy(pool);
    pool = NULL;
    if (module) check_equal(toad_script_module_destroy(module, host_result), TOAD_SCRIPT_STATUS_OK);
    module = NULL;
    if (host_result) toad_script_result_destroy(host_result);
    host_result = NULL;
    toad_script_free(ctx);
    ctx = NULL;
    if (module_path) {
      tt_remove_file(module_path);
      free(module_path);
    }
    module_path = NULL;
    toad_free(first_ast);
    toad_free(second_ast);
    first_ast = second_ast = NULL;
  }

  it("runs isolated host exports in interpreter and JIT from concurrent submitters") {
    check_equal(ts_worker_pool_create(&default_config, &pool), TOAD_SCRIPT_STATUS_OK);
    producer_t producers[] = {{.pool = pool, .base = 10}, {.pool = pool, .base = 20},
                              {.pool = pool, .base = 30}, {.pool = pool, .base = 40}};
    sync_thread_t threads[4] = {0};
    size_t started = 0;
    for (; started < 4; ++started) {
      if (sync_thread_create(&threads[started], run_producer, &producers[started]) != 0) break;
    }
    for (size_t i = 0; i < started; ++i) {
      int status = sync_thread_join(&threads[i]);
      check_equal(status, 0);
    }
    check_equal(started, (size_t)4);
    for (size_t i = 0; i < started; ++i) {
      check_equal(producers[i].status, TOAD_SCRIPT_STATUS_OK);
      check_equal(producers[i].sum, (double)(producers[i].base * 4 + 6));
    }
  }

  it("copies nested inputs before returning from submit and detaches joined results") {
    check_equal(ts_worker_pool_create(&default_config, &pool), TOAD_SCRIPT_STATUS_OK);
    char source[] = "function echo(v) { return v; } export(\"echo\");";
    char key[] = "name";
    char name[] = "Ada";
    toad_script_record_entry_view_t field = {.key = {key, 4}};
    field.value.kind = TOAD_SCRIPT_VALUE_STRING;
    field.value.as.string = (toad_script_string_view_t){name, 3};
    toad_script_value_view_t record = {.kind = TOAD_SCRIPT_VALUE_RECORD};
    record.as.record = (toad_script_record_view_t){&field, 1};
    const ts_worker_request_t req = {
      {source, sizeof(source) - 1}, {"echo", 4}, {&record, 1}, TOAD_SCRIPT_EXEC_INTERPRETER,
    };
    ts_worker_handle_t handle;
    check_equal(ts_worker_submit(pool, &req, &handle), TOAD_SCRIPT_STATUS_OK);
    memset(source, 'x', sizeof(source) - 1);
    memcpy(key, "flag", 4);
    memcpy(name, "Eve", 3);
    field.value = number(8);
    ts_worker_pool_close(pool);
    check_equal(ts_worker_join(pool, handle, &result), TOAD_SCRIPT_STATUS_OK);
    check_equal(result.status, TOAD_SCRIPT_STATUS_OK);
    ts_worker_pool_destroy(pool);
    pool = NULL;

    toad_script_value_view_t value;
    check_equal(ts_worker_result_get_value(&result, &value), TOAD_SCRIPT_STATUS_OK);
    check_equal(value.kind, TOAD_SCRIPT_VALUE_RECORD);
    check_equal(value.as.record.count, (size_t)1);
    const toad_script_record_entry_view_t *entry = value.as.record.entries;
    check_equal(entry->key.size, (size_t)4);
    check_equal(memcmp(entry->key.data, "name", 4), 0);
    check_equal(entry->value.kind, TOAD_SCRIPT_VALUE_STRING);
    check_equal(entry->value.as.string.size, (size_t)3);
    check_equal(memcmp(entry->value.as.string.data, "Ada", 3), 0);
  }

  it("bounds admission until a join consumes the last slot and rejects stale handles") {
    ts_worker_pool_config_t config = default_config;
    config.capacity = 1;
    check_equal(ts_worker_pool_create(&config, &pool), TOAD_SCRIPT_STATUS_OK);
    toad_script_value_view_t args[] = {number(2), number(3)};
    ts_worker_request_t request = sum_request(args, TOAD_SCRIPT_EXEC_INTERPRETER);
    ts_worker_handle_t first;
    ts_worker_handle_t second;
    check_equal(ts_worker_submit(pool, &request, &first), TOAD_SCRIPT_STATUS_OK);
    check_equal(ts_worker_submit(pool, &request, &second), TOAD_SCRIPT_STATUS_LIMIT_EXCEEDED);
    check_equal(ts_worker_join(pool, first, &result), TOAD_SCRIPT_STATUS_OK);
    check_equal(result.status, TOAD_SCRIPT_STATUS_OK);
    ts_worker_result_dispose(&result);

    check_equal(ts_worker_submit(pool, &request, &second), TOAD_SCRIPT_STATUS_OK);
    check_equal(first.slot, second.slot);
    check_not_equal(first.generation, second.generation);
    check_equal(ts_worker_join(pool, first, &result), TOAD_SCRIPT_STATUS_NOT_FOUND);
    ts_worker_pool_close(pool);
    check_equal(ts_worker_submit(pool, &request, &first), TOAD_SCRIPT_STATUS_INVALID_STATE);
    check_equal(ts_worker_join(pool, second, &result), TOAD_SCRIPT_STATUS_OK);
    check_equal(result.status, TOAD_SCRIPT_STATUS_OK);
  }

  it("rejects cyclic or oversized input without losing the reserved slot") {
    ts_worker_pool_config_t config = default_config;
    config.capacity = 1;
    config.max_payload_bytes = 512;
    check_equal(ts_worker_pool_create(&config, &pool), TOAD_SCRIPT_STATUS_OK);
    ts_worker_handle_t handle;
    toad_script_value_view_t args[] = {number(2), number(3)};
    ts_worker_request_t request = sum_request(args, TOAD_SCRIPT_EXEC_INTERPRETER);
    args[0].kind = TOAD_SCRIPT_VALUE_ARRAY;
    args[0].as.array = (toad_script_array_view_t){args, 1};
    check_equal(ts_worker_submit(pool, &request, &handle), TOAD_SCRIPT_STATUS_VALIDATION_ERROR);
    char large_text[600];
    memset(large_text, 'x', sizeof(large_text));
    args[0].kind = TOAD_SCRIPT_VALUE_STRING;
    args[0].as.string = (toad_script_string_view_t){large_text, sizeof(large_text)};
    check_equal(ts_worker_submit(pool, &request, &handle), TOAD_SCRIPT_STATUS_LIMIT_EXCEEDED);
    args[0] = number(2);
    check_equal(ts_worker_submit(pool, &request, &handle), TOAD_SCRIPT_STATUS_OK);
    check_equal(ts_worker_join(pool, handle, &result), TOAD_SCRIPT_STATUS_OK);
    check_equal(result.status, TOAD_SCRIPT_STATUS_OK);
  }

  it("rejects malformed AST pointer fields at the Worker boundary") {
    check_equal(ts_worker_pool_create(&default_config, &pool), TOAD_SCRIPT_STATUS_OK);
    ts_worker_handle_t handle;
    ts_worker_request_t request = {
      .entry = {"run", 3}, .mode = TOAD_SCRIPT_EXEC_INTERPRETER,
    };

    toad_node_t bad_string = {.type = TOAD_NODE_STRING};
    bad_string.data.string.value = (vstr){NULL, 1};
    request.ast = &bad_string;
    check_equal(ts_worker_submit(pool, &request, &handle),
                TOAD_SCRIPT_STATUS_VALIDATION_ERROR);

    toad_node_t assertion = {.type = TOAD_NODE_TYPE_ASSERTION};
    assertion.data.type_assertion.kind = TOAD_ASSERT_NON_NULL;
    request.ast = &assertion;
    check_equal(ts_worker_submit(pool, &request, &handle),
                TOAD_SCRIPT_STATUS_VALIDATION_ERROR);
    assertion.data.type_assertion.expression = &(toad_node_t){.type = TOAD_NODE_NULL};
    assertion.data.type_assertion.kind = TOAD_ASSERT_AS;
    check_equal(ts_worker_submit(pool, &request, &handle),
                TOAD_SCRIPT_STATUS_VALIDATION_ERROR);

    toad_node_t *bad_items[] = {NULL};
    toad_node_t bad_block = {.type = TOAD_NODE_BLOCK};
    bad_block.data.block.statements = bad_items;
    bad_block.data.block.count = 1;
    request.ast = &bad_block;
    check_equal(ts_worker_submit(pool, &request, &handle),
                TOAD_SCRIPT_STATUS_VALIDATION_ERROR);
  }

  it("publishes parse diagnostics and rejects ambient script calls") {
    check_equal(ts_worker_pool_create(&default_config, &pool), TOAD_SCRIPT_STATUS_OK);
    const char invalid[] = "function bad() {\nreturn 1 + }\nexport(\"bad\");";
    ts_worker_request_t request = {
      {invalid, sizeof(invalid) - 1}, {"bad", 3}, {NULL, 0}, TOAD_SCRIPT_EXEC_INTERPRETER,
    };
    ts_worker_handle_t handle;
    check_equal(ts_worker_submit(pool, &request, &handle), TOAD_SCRIPT_STATUS_OK);
    check_equal(ts_worker_join(pool, handle, &result), TOAD_SCRIPT_STATUS_OK);
    check_equal(result.status, TOAD_SCRIPT_STATUS_PARSE_ERROR);
    check_equal(result.line, (uint32_t)2);
    check_not_null(strstr(result.message, "expected an expression"));
    ts_worker_result_dispose(&result);

    const char ambient[] = "function bad() { return import(\"net\"); } export(\"bad\");";
    request.source = (toad_script_string_view_t){ambient, sizeof(ambient) - 1};
    check_equal(ts_worker_submit(pool, &request, &handle), TOAD_SCRIPT_STATUS_OK);
    check_equal(ts_worker_join(pool, handle, &result), TOAD_SCRIPT_STATUS_OK);
    check_not_equal(result.status, TOAD_SCRIPT_STATUS_OK);
    check_not_equal(result.message[0], 0);
  }

  it("reports output bytes beyond the transfer budget") {
    ts_worker_pool_config_t config = default_config;
    config.max_payload_bytes = 512;
    check_equal(ts_worker_pool_create(&config, &pool), TOAD_SCRIPT_STATUS_OK);
    const char source[] = "function expand(v) { return list(v,v,v,v,v,v,v,v); } export(\"expand\");";
    char text[100];
    memset(text, 'x', sizeof(text));
    toad_script_value_view_t arg = {.kind = TOAD_SCRIPT_VALUE_STRING};
    arg.as.string = (toad_script_string_view_t){text, sizeof(text)};
    const ts_worker_request_t request = {
      {source, sizeof(source) - 1}, {"expand", 6}, {&arg, 1}, TOAD_SCRIPT_EXEC_INTERPRETER,
    };
    ts_worker_handle_t handle;
    check_equal(ts_worker_submit(pool, &request, &handle), TOAD_SCRIPT_STATUS_OK);
    check_equal(ts_worker_join(pool, handle, &result), TOAD_SCRIPT_STATUS_OK);
    check_equal(result.status, TOAD_SCRIPT_STATUS_LIMIT_EXCEEDED);
    check_not_equal(result.message[0], 0);
  }

  it("reports an expired monotonic deadline as a terminal result") {
    check_equal(ts_worker_pool_create(&default_config, &pool), TOAD_SCRIPT_STATUS_OK);
    toad_script_value_view_t args[] = {number(2), number(3)};
    ts_worker_request_t request = sum_request(args, TOAD_SCRIPT_EXEC_INTERPRETER);
    request.deadline_ms = monotonic_ms();
    check(request.deadline_ms > 0);
    ts_worker_handle_t handle;
    check_equal(ts_worker_submit(pool, &request, &handle), TOAD_SCRIPT_STATUS_OK);
    check_equal(ts_worker_join(pool, handle, &result), TOAD_SCRIPT_STATUS_OK);
    check_equal(result.status, TOAD_SCRIPT_STATUS_INTERRUPTED);
    check_equal(result.phase, TOAD_SCRIPT_ERROR_PHASE_INTERRUPT);
    check_not_null(strstr(result.message, "timed out"));
  }

  it("interrupts Worker preparation and initializers in both execution modes") {
    static const char initializer[] =
        "counter = 0; while (counter < 4) { counter = counter + 1; }"
        "function read() { return counter; } export(\"read\");";
    const toad_script_string_view_t source = {initializer, sizeof(initializer) - 1};
    ctx = toad_script_init(TOAD_SCRIPT_INIT_BARE);
    check_not_null(ctx);
    check_equal(toad_script_result_create(ctx, &host_result), TOAD_SCRIPT_STATUS_OK);
    toad_script_module_options_t module_options;
    toad_script_module_options_init(&module_options);
    module_options.flags = TOAD_SCRIPT_MODULE_EXPLICIT_CALLS;
    for (unsigned poll = 2; poll <= 4; ++poll) {
      unsigned remaining = poll;
      check_equal(ts_host_module_compile_worker(ctx, source, NULL, &module_options, interrupt_on_poll,
                                                &remaining, host_result, &module),
                  TOAD_SCRIPT_STATUS_INTERRUPTED);
      check_null(module);
      toad_script_error_info_t error;
      check_equal(toad_script_result_get_error(host_result, &error), TOAD_SCRIPT_STATUS_OK);
      check_equal(error.phase, TOAD_SCRIPT_ERROR_PHASE_INTERRUPT);
    }
    check_equal(ts_host_module_compile_worker(ctx, source, NULL, &module_options, NULL,
                                              NULL, host_result, &module), TOAD_SCRIPT_STATUS_OK);
    const toad_script_execution_mode_t modes[] = {TOAD_SCRIPT_EXEC_INTERPRETER, TOAD_SCRIPT_EXEC_JIT};
    for (size_t i = 0; i < sizeof(modes) / sizeof(modes[0]); ++i) {
      unsigned remaining = 2;
      toad_script_instance_options_t instance_options;
      toad_script_instance_options_init(&instance_options);
      instance_options.mode = modes[i];
      toad_script_call_options_t call_options;
      toad_script_call_options_init(&call_options);
      call_options.interrupt = interrupt_on_poll;
      call_options.interrupt_user_data = &remaining;
      toad_script_instance_t *instance = NULL;
      toad_script_status_t status = ts_host_instance_create_worker(
          module, &instance_options, &call_options, host_result, &instance);
      check_equal(status, TOAD_SCRIPT_STATUS_INTERRUPTED);
      if (instance) (void)toad_script_instance_destroy(instance, host_result);
      check_null(instance);
      toad_script_error_info_t error;
      check_equal(toad_script_result_get_error(host_result, &error), TOAD_SCRIPT_STATUS_OK);
      check_equal(error.phase, TOAD_SCRIPT_ERROR_PHASE_INTERRUPT);
    }
  }

  it("rejects nested Worker submission in a source module") {
    check_equal(ts_worker_pool_create(&default_config, &pool), TOAD_SCRIPT_STATUS_OK);
    static const char nested[] = "function nested() { return worker.spawn(1, []); } export(\"nested\");";
    const ts_worker_request_t request = {
      .source = {nested, sizeof(nested) - 1}, .entry = {"nested", 6}, .mode = TOAD_SCRIPT_EXEC_JIT,
    };
    ts_worker_handle_t handle;
    check_equal(ts_worker_submit(pool, &request, &handle), TOAD_SCRIPT_STATUS_OK);
    check_equal(ts_worker_join(pool, handle, &result), TOAD_SCRIPT_STATUS_OK);
    check_equal(result.status, TOAD_SCRIPT_STATUS_VALIDATION_ERROR);
    check_equal(result.phase, TOAD_SCRIPT_ERROR_PHASE_COMPILE);
  }

  it("bounds recursive calls made by Worker module initializers") {
    check_equal(ts_worker_pool_create(&default_config, &pool), TOAD_SCRIPT_STATUS_OK);
    static const char bounded[] =
        "value = descend(10.0);"
        "function descend(n) { if (n <= 0.0) { return 0.0; } return descend(n - 1.0) + 1.0; }"
        "function read() { return value; } export(\"read\");";
    static const char recursive[] =
        "function descend() { return descend() + 1.0; }"
        "value = descend(); function read() { return value; } export(\"read\");";
    ts_worker_request_t request = {
      .source = {recursive, sizeof(recursive) - 1}, .entry = {"read", 4},
      .mode = TOAD_SCRIPT_EXEC_INTERPRETER,
    };
    for (int i = 0; i < 2; ++i) {
      ts_worker_handle_t handle;
      request.source = (toad_script_string_view_t){bounded, sizeof(bounded) - 1};
      check_equal(ts_worker_submit(pool, &request, &handle), TOAD_SCRIPT_STATUS_OK);
      check_equal(ts_worker_join(pool, handle, &result), TOAD_SCRIPT_STATUS_OK);
      toad_script_value_view_t value;
      check_equal(ts_worker_result_get_value(&result, &value), TOAD_SCRIPT_STATUS_OK);
      check_equal(value.kind, TOAD_SCRIPT_VALUE_NUMBER);
      check_equal(value.as.number, 10.0);
      ts_worker_result_dispose(&result);
      request.source = (toad_script_string_view_t){recursive, sizeof(recursive) - 1};
      check_equal(ts_worker_submit(pool, &request, &handle), TOAD_SCRIPT_STATUS_OK);
      check_equal(ts_worker_join(pool, handle, &result), TOAD_SCRIPT_STATUS_OK);
      check_equal(result.status, TOAD_SCRIPT_STATUS_LIMIT_EXCEEDED);
      check_equal(result.phase, TOAD_SCRIPT_ERROR_PHASE_INSTANTIATE);
      check_not_null(strstr(result.message, "recursion quota"));
      ts_worker_result_dispose(&result);
      request.mode = TOAD_SCRIPT_EXEC_JIT;
    }
  }

  it("preserves native initializer loop results in interpreter and JIT") {
    check_equal(ts_worker_pool_create(&default_config, &pool), TOAD_SCRIPT_STATUS_OK);
    static const char loops[] =
        "value = 0.0; while (value < 3.0) { value = value + 1.0; }"
        "for (i = 0.0; i < 3.0; i = i + 1.0) { value = value + 10.0; }"
        "do { value = value + 100.0; } while (value < 200.0);"
        "function read() { return value; } export(\"read\");";
    ts_worker_request_t request = {
      .source = {loops, sizeof(loops) - 1}, .entry = {"read", 4}, .mode = TOAD_SCRIPT_EXEC_INTERPRETER,
    };
    for (int i = 0; i < 2; ++i) {
      ts_worker_handle_t handle;
      check_equal(ts_worker_submit(pool, &request, &handle), TOAD_SCRIPT_STATUS_OK);
      check_equal(ts_worker_join(pool, handle, &result), TOAD_SCRIPT_STATUS_OK);
      toad_script_value_view_t value;
      check_equal(ts_worker_result_get_value(&result, &value), TOAD_SCRIPT_STATUS_OK);
      check_equal(value.kind, TOAD_SCRIPT_VALUE_NUMBER);
      check_equal(value.as.number, 233.0);
      ts_worker_result_dispose(&result);
      request.mode = TOAD_SCRIPT_EXEC_JIT;
    }
  }

  it("shuts down a pool with a finished result and pending batch dispatches") {
    ts_worker_pool_config_t config = default_config;
    config.workers = 1;
    check_equal(ts_worker_pool_create(&config, &pool), TOAD_SCRIPT_STATUS_OK);
    const toad_script_value_view_t args[] = {number(2), number(3)};
    const ts_worker_request_t sum = sum_request(args, TOAD_SCRIPT_EXEC_INTERPRETER);
    ts_worker_handle_t finished, fence, batch;
    check_equal(ts_worker_submit(pool, &sum, &finished), TOAD_SCRIPT_STATUS_OK);
    check_equal(ts_worker_submit(pool, &sum, &fence), TOAD_SCRIPT_STATUS_OK);
    check_equal(ts_worker_join(pool, fence, &result), TOAD_SCRIPT_STATUS_OK);
    ts_worker_result_dispose(&result);

    first_ast = toad_parse("function twice(x) { return x * 2; } export(\"twice\");", 0);
    check_not_null(first_ast);
    const ts_worker_request_t request = {
      .entry = {"twice", 5}, .mode = TOAD_SCRIPT_EXEC_JIT, .ast = first_ast,
    };
    const double numbers[] = {1, 2, 3};
    const ts_worker_map_options_t options = {numbers, 3, 1};
    check_equal(ts_worker_submit_map(pool, &request, &options, &batch), TOAD_SCRIPT_STATUS_OK);
    ts_worker_pool_shutdown(pool);
    ts_worker_pool_shutdown(pool);
    check_equal(ts_worker_submit(pool, &sum, &fence), TOAD_SCRIPT_STATUS_INVALID_STATE);
    check_equal(ts_worker_join(pool, finished, &result), TOAD_SCRIPT_STATUS_OK);
    check_equal(result.status, TOAD_SCRIPT_STATUS_OK);
    ts_worker_result_dispose(&result);
    check_equal(ts_worker_join(pool, batch, &result), TOAD_SCRIPT_STATUS_OK);
    if (result.status == TOAD_SCRIPT_STATUS_OK) {
      toad_script_value_view_t value;
      check_equal(ts_worker_result_get_value(&result, &value), TOAD_SCRIPT_STATUS_OK);
      check_equal(value.kind, TOAD_SCRIPT_VALUE_ARRAY);
      check_equal(value.as.array.count, (size_t)3);
    } else {
      check_equal(result.status, TOAD_SCRIPT_STATUS_INTERRUPTED);
      check_equal(result.phase, TOAD_SCRIPT_ERROR_PHASE_INTERRUPT);
      check_not_null(strstr(result.message, "Worker cancelled"));
    }
  }

  it("applies a new context memory policy to submissions after the pool starts") {
    ctx = toad_script_init(TOAD_SCRIPT_INIT_BARE);
    check_not_null(ctx);
    toad_script_memory_policy_t policy;
    check_equal(toad_script_memory_policy_init(TOAD_SCRIPT_MEMORY_SANDBOX, &policy), 0);
    policy.max_external_value_bytes = 16;
    check_equal(toad_script_set_memory_policy(ctx, &policy), 0);
    check_not_equal(toad_script_run(ctx, "h = worker.spawn(x => x, [42]);"), 0);
    policy.max_external_value_bytes = 8 * 1024;
    check_equal(toad_script_set_memory_policy(ctx, &policy), 0);
    check_equal(toad_script_run(ctx, "h = worker.spawn(x => x, [42]); value = await h;"), 0);
    check_equal(toad_script_get_num(ctx, "value"), 42.0);
    policy.max_external_value_bytes = 16;
    check_equal(toad_script_set_memory_policy(ctx, &policy), 0);
    check_not_equal(toad_script_run(ctx, "h = worker.spawn(x => x, [42]);"), 0);
  }

  it("evicts cache arenas at the idle watermark and preserves detached results") {
    ts_worker_pool_config_t config = default_config;
    config.workers = 1;
    config.arena_trim_bytes = 1;
    check_equal(ts_worker_pool_create(&config, &pool), TOAD_SCRIPT_STATUS_OK);
    const toad_script_value_view_t args[] = {number(2), number(3)};
    ts_worker_request_t request = sum_request(args, TOAD_SCRIPT_EXEC_INTERPRETER);
    ts_worker_handle_t handle;
    check_equal(ts_worker_submit(pool, &request, &handle), TOAD_SCRIPT_STATUS_OK);
    check_equal(ts_worker_join(pool, handle, &result), TOAD_SCRIPT_STATUS_OK);
    toad_script_value_view_t value;
    check_equal(ts_worker_result_get_value(&result, &value), TOAD_SCRIPT_STATUS_OK);
    check_equal(value.as.number, 5.0);
    check_equal(ts_worker_submit(pool, &request, &handle), TOAD_SCRIPT_STATUS_OK);
    ts_worker_result_t second = {0};
    check_equal(ts_worker_join(pool, handle, &second), TOAD_SCRIPT_STATUS_OK);
    check_equal(second.status, TOAD_SCRIPT_STATUS_OK);
    ts_worker_result_dispose(&second);
    ts_worker_cache_stats_t stats;
    ts_worker_cache_stats(pool, &stats);
    check_equal(stats.compile_attempts, (uint64_t)2);
    check_equal(stats.cache_hits, (uint64_t)0);
    check_equal(stats.cache_evictions, (uint64_t)2);
    ts_worker_pool_destroy(pool);
    pool = NULL;
    check_equal(ts_worker_result_get_value(&result, &value), TOAD_SCRIPT_STATUS_OK);
    check_equal(value.as.number, 5.0);
  }

  it("spawns a module export using script options and joins a typed result in JIT") {
    ctx = toad_script_init(TOAD_SCRIPT_INIT_BARE);
    check_not_null(ctx);
    module_path = tt_make_temp_file("toad-worker", ".toad");
    check_not_null(module_path);
    check_equal(tt_write_file(module_path, sum_source, sizeof(sum_source) - 1), 0);
    toad_script_bind_str(ctx, "module_path", module_path);
    check_equal(toad_script_run_jit(ctx,
        "h = worker.spawn({module: module_path, entry: \"add\"}, [19, 23],"
        "                 {mode: \"jit\", timeout_ms: 5000});"
        "value = await h;"), 0);
    check_equal(toad_script_get_num(ctx, "value"), 42.0);
  }

  it("executes copied functions in both backends and collects results in handle order") {
    ctx = toad_script_init(TOAD_SCRIPT_INIT_BARE);
    check_not_null(ctx);
    check_equal(toad_script_run(ctx,
        "first = worker.spawn(x => x * 2, [21]);"
        "second = worker.spawn(function(x) { return x + 1; }, [9], {mode: \"jit\"});"
        "values = worker.join_all(list(second, first));"
        "answer = values[0] * 100 + values[1];"), 0);
    check_equal(toad_script_get_num(ctx, "answer"), 1042.0);
    check_not_equal(toad_script_run(ctx, "worker.join(first);"), 0);
    check_not_null(strstr(toad_script_get_error(ctx), "consumed WorkerHandle"));
  }

  it("submits a named script function from JIT") {
    ctx = toad_script_init(TOAD_SCRIPT_INIT_BARE);
    check_not_null(ctx);
    check_equal(toad_script_run_jit(ctx,
        "function advance(x) { return x + 2; }"
        "h = worker.spawn(advance, [40]); answer = await h;"), 0);
    check_equal(toad_script_get_num(ctx, "answer"), 42.0);
  }

  it("rejects captured variables at the script submission boundary") {
    ctx = toad_script_init(TOAD_SCRIPT_INIT_BARE);
    check_not_null(ctx);
    check_not_equal(toad_script_run(ctx,
        "outer = 5; worker.spawn(x => x + outer, [1]);"), 0);
    check_not_null(strstr(toad_script_get_error(ctx), "captured variables"));
    check_not_equal(toad_script_run(ctx,
        "outer = 9; worker.spawn(() => ({key: outer}));"), 0);
    check_not_null(strstr(toad_script_get_error(ctx), "captured variables"));
  }

  it("awaits a Worker in a Task coroutine and resumes with its Task identity") {
    ctx = toad_script_init(TOAD_SCRIPT_INIT_BARE);
    check_not_null(ctx);
    check_equal(toad_script_run(ctx,
        "task_id = task.spawn(async () => {"
        "  h = worker.spawn(x => x * 2, [21]);"
        "  await task.yield();"
        "  result = await h;"
        "  await task.yield();"
        "  return result;"
        "});"), 0);
    for (int i = 0; i < 500 && toad_script_task_active_count(ctx); ++i) sleep_ms(2);
    check_equal(toad_script_task_active_count(ctx), (size_t)0);
    check_equal(toad_script_run(ctx, "answer = task.result(task_id);"), 0);
    check_equal(toad_script_get_num(ctx, "answer"), 42.0);
  }

  it("publishes cancellation only when the script request wins before completion") {
    ctx = toad_script_init(TOAD_SCRIPT_INIT_BARE);
    check_not_null(ctx);
    check_equal(toad_script_run(ctx,
        "h = worker.spawn(x => x, [42]); requested = worker.cancel(h);"), 0);
    int won = toad_script_get_num(ctx, "requested") != 0.0;
    int status = toad_script_run(ctx, "answer = worker.join(h);");
    if (won) {
      check_not_equal(status, 0);
      check_not_null(strstr(toad_script_get_error(ctx), "Worker cancelled"));
    } else {
      check_equal(status, 0);
      check_equal(toad_script_get_num(ctx, "answer"), 42.0);
    }
  }

  it("drains an uncollected Worker and its Task waiter during context shutdown") {
    ctx = toad_script_init(TOAD_SCRIPT_INIT_BARE);
    check_not_null(ctx);
    check_equal(toad_script_run(ctx,
        "h = worker.spawn(x => x * 2, [21]);"
        "waiter = task.spawn(async () => { return await h; });"), 0);
    check_equal(toad_script_result_create(ctx, &host_result), TOAD_SCRIPT_STATUS_OK);
    toad_script_free(ctx);
    ctx = NULL;
  }

  it("keeps the most recently used module and evicts a cold entry") {
    ts_worker_pool_config_t config = default_config;
    config.workers = 1;
    check_equal(ts_worker_pool_create(&config, &pool), TOAD_SCRIPT_STATUS_OK);
    const toad_script_value_view_t args[] = {number(2), number(3)};
    ts_worker_request_t request = sum_request(args, TOAD_SCRIPT_EXEC_INTERPRETER);
    ts_worker_handle_t handle;
    for (size_t i = 0; i < 9; ++i) {
      char source[128];
      double expected = 5.0;
      if (i == 8) {
        request = sum_request(args, TOAD_SCRIPT_EXEC_JIT);
      } else if (i) {
        int length = snprintf(source, sizeof(source),
                             "function add(a,b) { return a+b+%u; } export(\"add\");", (unsigned)i);
        check(length > 0 && (size_t)length < sizeof(source));
        request.source = (toad_script_string_view_t){source, (size_t)length};
        expected += (double)i;
      }
      check_equal(ts_worker_submit(pool, &request, &handle), TOAD_SCRIPT_STATUS_OK);
      check_equal(ts_worker_join(pool, handle, &result), TOAD_SCRIPT_STATUS_OK);
      check_equal(result.status, TOAD_SCRIPT_STATUS_OK);
      toad_script_value_view_t value;
      check_equal(ts_worker_result_get_value(&result, &value), TOAD_SCRIPT_STATUS_OK);
      check_equal(value.kind, TOAD_SCRIPT_VALUE_NUMBER);
      check_equal(value.as.number, expected);
      ts_worker_result_dispose(&result);
    }
    ts_worker_cache_stats_t stats;
    ts_worker_cache_stats(pool, &stats);
    check_equal(stats.compile_attempts, (uint64_t)8);
    check_equal(stats.cache_hits, (uint64_t)1);
    check_equal(stats.cache_evictions, (uint64_t)0);

    const char extra[] = "function add(a,b) { return a+b+9; } export(\"add\");";
    request.source = (toad_script_string_view_t){extra, sizeof(extra) - 1};
    check_equal(ts_worker_submit(pool, &request, &handle), TOAD_SCRIPT_STATUS_OK);
    check_equal(ts_worker_join(pool, handle, &result), TOAD_SCRIPT_STATUS_OK);
    check_equal(result.status, TOAD_SCRIPT_STATUS_OK);
    ts_worker_result_dispose(&result);

    request = sum_request(args, TOAD_SCRIPT_EXEC_INTERPRETER);
    check_equal(ts_worker_submit(pool, &request, &handle), TOAD_SCRIPT_STATUS_OK);
    check_equal(ts_worker_join(pool, handle, &result), TOAD_SCRIPT_STATUS_OK);
    check_equal(result.status, TOAD_SCRIPT_STATUS_OK);
    ts_worker_cache_stats(pool, &stats);
    check_equal(stats.compile_attempts, (uint64_t)9);
    check_equal(stats.cache_hits, (uint64_t)2);
    check_equal(stats.cache_evictions, (uint64_t)1);
  }

  it("retains checked Worker expressions and keys by assertion, readonly and indexed types") {
    ts_worker_pool_config_t config = default_config;
    config.workers = 1;
    check_equal(ts_worker_pool_create(&config, &pool), TOAD_SCRIPT_STATUS_OK);
    const char *pairs[][2] = {
      {"function add(a,b){return (a!+b) as number;}\nexport(\"add\");",
       "function add(a,b){return (a!+b) satisfies number;}\nexport(\"add\");"},
      {"function add(a,b){let xs:readonly number[]=[a,b];return xs[0]+xs[1];}export(\"add\");",
       "function add(a,b){let xs:number[]=[a,b];return xs[0]+xs[1];}export(\"add\");"},
      {"function add(a,b){return (a+b) as [number,number][0];}export(\"add\");",
       "function add(a,b){return (a+b) as [number,number][1];}export(\"add\");"}
    };
    const toad_script_value_view_t args[] = {number(40), number(2)};
    ts_worker_request_t request = sum_request(args, TOAD_SCRIPT_EXEC_INTERPRETER);
    request.source = (toad_script_string_view_t){0};
    for (size_t pair=0; pair<sizeof(pairs)/sizeof(pairs[0]); ++pair) {
      first_ast = toad_parse(pairs[pair][0],0);
      second_ast = toad_parse(pairs[pair][1],0);
      check_not_null(first_ast);
      check_not_null(second_ast);
      for (size_t i=0; i<3; ++i) {
        request.ast = i == 1 ? second_ast : first_ast;
        ts_worker_handle_t handle;
        check_equal(ts_worker_submit(pool, &request, &handle), TOAD_SCRIPT_STATUS_OK);
        check_equal(ts_worker_join(pool, handle, &result), TOAD_SCRIPT_STATUS_OK);
        check_equal(result.status, TOAD_SCRIPT_STATUS_OK);
        toad_script_value_view_t value;
        check_equal(ts_worker_result_get_value(&result, &value),TOAD_SCRIPT_STATUS_OK);
        check_equal(value.as.number,42.0);
        ts_worker_result_dispose(&result);
      }
      ts_worker_cache_stats_t stats;
      ts_worker_cache_stats(pool,&stats);
      check_equal(stats.compile_attempts,(uint64_t)(2*(pair+1)));
      check_equal(stats.cache_hits,(uint64_t)(pair+1));
      toad_free(first_ast);
      toad_free(second_ast);
      first_ast=second_ast=NULL;
    }
  }

  it("caches independently validated recursive annotations without hashing addresses") {
    ts_worker_pool_config_t config = default_config;
    config.workers = 1;
    config.max_value_depth = 16;
    check_equal(ts_worker_pool_create(&config, &pool), TOAD_SCRIPT_STATUS_OK);
    const char *source = "type Link={v:number,next?:Link};"
                         "function add(a,b){let n:Link={v:a,next:{v:b}};return n.v+n.next!.v;}"
                         "export(\"add\");";
    first_ast = toad_parse(source, 0);
    second_ast = toad_parse(source, 0);
    check_not_null(first_ast);
    check_not_null(second_ast);
    const toad_script_value_view_t args[] = {number(40), number(2)};
    ts_worker_request_t request = sum_request(args, TOAD_SCRIPT_EXEC_INTERPRETER);
    request.source = (toad_script_string_view_t){0};
    for (int i = 0; i < 2; ++i) {
      char error[256];
      toad_node_t *tree = i ? second_ast : first_ast;
      check_equal(toad_validate(tree, NULL, error, sizeof(error)), 0);
      request.ast = tree;
      ts_worker_handle_t handle;
      check_equal(ts_worker_submit(pool, &request, &handle), TOAD_SCRIPT_STATUS_OK);
      check_equal(ts_worker_join(pool, handle, &result), TOAD_SCRIPT_STATUS_OK);
      check_equal(result.status, TOAD_SCRIPT_STATUS_OK);
      toad_script_value_view_t value;
      check_equal(ts_worker_result_get_value(&result, &value), TOAD_SCRIPT_STATUS_OK);
      check_equal(value.as.number, 42.0);
      ts_worker_result_dispose(&result);
    }
    ts_worker_cache_stats_t stats;
    ts_worker_cache_stats(pool, &stats);
    check_equal(stats.compile_attempts, (uint64_t)1);
    check_equal(stats.cache_hits, (uint64_t)1);
  }

  it("distinguishes AST operators in the cache key") {
    ts_worker_pool_config_t config = default_config;
    config.workers = 1;
    check_equal(ts_worker_pool_create(&config, &pool), TOAD_SCRIPT_STATUS_OK);
    first_ast = toad_parse("function add(a,b) { return a+b; } export(\"add\");", 0);
    second_ast = toad_parse("function add(a,b) { return a-b; } export(\"add\");", 0);
    check_not_null(first_ast);
    check_not_null(second_ast);
    const toad_script_value_view_t args[] = {number(9), number(3)};
    ts_worker_request_t request = sum_request(args, TOAD_SCRIPT_EXEC_INTERPRETER);
    request.source = (toad_script_string_view_t){0};
    for (size_t i = 0; i < 3; ++i) {
      request.ast = i == 1 ? second_ast : first_ast;
      ts_worker_handle_t handle;
      check_equal(ts_worker_submit(pool, &request, &handle), TOAD_SCRIPT_STATUS_OK);
      check_equal(ts_worker_join(pool, handle, &result), TOAD_SCRIPT_STATUS_OK);
      check_equal(result.status, TOAD_SCRIPT_STATUS_OK);
      toad_script_value_view_t value;
      check_equal(ts_worker_result_get_value(&result, &value), TOAD_SCRIPT_STATUS_OK);
      check_equal(value.as.number, i == 1 ? 6.0 : 12.0);
      ts_worker_result_dispose(&result);
    }
    ts_worker_cache_stats_t stats;
    ts_worker_cache_stats(pool, &stats);
    check_equal(stats.compile_attempts, (uint64_t)2);
    check_equal(stats.cache_hits, (uint64_t)1);
  }

  it("admits each batch atomically and preserves the numeric snapshot") {
    ts_worker_pool_config_t config = default_config;
    config.capacity = 2;
    check_equal(ts_worker_pool_create(&config, &pool), TOAD_SCRIPT_STATUS_OK);
    first_ast = toad_parse("function double(x) { return x*2; } export(\"double\");", 0);
    check_not_null(first_ast);
    const ts_worker_request_t request = {
      .entry = {"double", 6}, .mode = TOAD_SCRIPT_EXEC_INTERPRETER, .ast = first_ast,
    };
    double numbers[] = {3.0, 4.0, 5.0};
    ts_worker_map_options_t options = {numbers, 3, 1};
    ts_worker_handle_t handle;
    check_equal(ts_worker_submit_map(pool, &request, &options, &handle),
                TOAD_SCRIPT_STATUS_LIMIT_EXCEEDED);
    options.chunk_size = 2;
    check_equal(ts_worker_submit_map(pool, &request, &options, &handle), TOAD_SCRIPT_STATUS_OK);
    numbers[0] = numbers[1] = numbers[2] = 0.0;
    check_equal(ts_worker_join(pool, handle, &result), TOAD_SCRIPT_STATUS_OK);
    check_equal(result.status, TOAD_SCRIPT_STATUS_OK);
    ts_worker_pool_destroy(pool);
    pool = NULL;
    toad_script_value_view_t value;
    check_equal(ts_worker_result_get_value(&result, &value), TOAD_SCRIPT_STATUS_OK);
    check_equal(value.kind, TOAD_SCRIPT_VALUE_ARRAY);
    check_equal(value.as.array.count, (size_t)3);
    for (size_t i = 0; i < value.as.array.count; ++i)
      check_equal(value.as.array.items[i].as.number, 6.0 + (double)i * 2);
  }

  it("maps vectors by index and returns an empty list for empty input") {
    ctx = toad_script_init(TOAD_SCRIPT_INIT_BARE);
    check_not_null(ctx);
    check_equal(toad_script_run_jit(ctx,
        "function square(x) { return x*x; }"
        "h = worker.map([1,2,3,4,5], square, {chunk_size: 2, mode: \"jit\"});"
        "values = await h;"
        "empty = await worker.map([], y => y);"
        "size = values.length(); empty_size = empty.length();"
        "answer = values[0]*1000 + values[2]*100 + values[4];"), 0);
    check_equal(toad_script_get_num(ctx, "size"), 5.0);
    check_equal(toad_script_get_num(ctx, "empty_size"), 0.0);
    check_equal(toad_script_get_num(ctx, "answer"), 1925.0);
  }

  it("collects list records and raises the first failing range") {
    ctx = toad_script_init(TOAD_SCRIPT_INIT_BARE);
    check_not_null(ctx);
    check_equal(toad_script_run(ctx,
        "inputs = list({n: 1}, {n: 4}, {n: 7});"
        "h = worker.map(inputs, x => ({twice: x.n*2}), {chunk_size: 1});"
        "values = await h;"
        "answer = values[1].twice;"), 0);
    check_equal(toad_script_get_num(ctx, "answer"), 8.0);
    check_not_equal(toad_script_run(ctx,
        "bad = worker.map([1,0,3], function(x) {"
        "  if (x == 0) { throw \"earliest failure\"; }"
        "  if (x == 3) { throw \"later failure\"; }"
        "  return x;"
        "}, {chunk_size: 1}); ignored = await bad;"), 0);
    check_not_null(strstr(toad_script_get_error(ctx), "earliest failure"));
  }

  it("applies the output node quota to the complete batch") {
    check_equal(ts_worker_pool_create(&default_config, &pool), TOAD_SCRIPT_STATUS_OK);
    first_ast = toad_parse(
        "function expand(x) { return list(x,x,x,x,x,x,x,x,x,x,x,x,x,x,x,x,x,x,x,x); }"
        "export(\"expand\");", 0);
    check_not_null(first_ast);
    const ts_worker_request_t request = {
      .entry = {"expand", 6}, .mode = TOAD_SCRIPT_EXEC_INTERPRETER, .ast = first_ast,
    };
    const double numbers[] = {1, 2, 3, 4};
    const ts_worker_map_options_t options = {numbers, 4, 1};
    ts_worker_handle_t handle;
    check_equal(ts_worker_submit_map(pool, &request, &options, &handle), TOAD_SCRIPT_STATUS_OK);
    check_equal(ts_worker_join(pool, handle, &result), TOAD_SCRIPT_STATUS_OK);
    check_equal(result.status, TOAD_SCRIPT_STATUS_LIMIT_EXCEEDED);
    check_not_null(strstr(result.message, "transfer budget"));
  }

  it("resumes a Task after all map chunks publish their results") {
    ctx = toad_script_init(TOAD_SCRIPT_INIT_BARE);
    check_not_null(ctx);
    check_equal(toad_script_run(ctx,
        "task_id = task.spawn(async () => {"
        "  h = worker.map([1,2,3,4,5,6], x => x+1, {chunk_size: 1});"
        "  values = await h;"
        "  return values[0]*100 + values[5];"
        "});"), 0);
    for (int i = 0; i < 500 && toad_script_task_active_count(ctx); ++i) sleep_ms(2);
    check_equal(toad_script_task_active_count(ctx), (size_t)0);
    check_equal(toad_script_run(ctx, "answer = task.result(task_id);"), 0);
    check_equal(toad_script_get_num(ctx, "answer"), 207.0);
  }
}
