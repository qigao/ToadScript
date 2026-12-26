#include "worker_pool.h"

#include "internal.h"
#include "worker_codec.h"
#include "core/clock.h"
#include <toad/engine.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
  TS_WORKER_MAX_THREADS = 32,
  TS_WORKER_MAX_SLOTS = 4096,
  TS_WORKER_MAX_VALUE_DEPTH = 64,
  TS_WORKER_MAX_RECURSION = 32,
  TS_WORKER_MAX_VALUE_NODES = 100000,
  TS_WORKER_MAX_PAYLOAD_BYTES = 16 * 1024 * 1024,
  TS_WORKER_CACHE_ENTRIES = 8,
  TS_WORKER_CACHE_KEY_BYTES = 1024 * 1024,
  TS_WORKER_ARENA_TRIM_BYTES = 64 * 1024 * 1024,
};

typedef enum {
  WORKER_SLOT_EMPTY,
  WORKER_SLOT_RESERVED,
  WORKER_SLOT_QUEUED,
  WORKER_SLOT_RUNNING,
  WORKER_SLOT_DONE,
} worker_slot_state_t;

typedef struct {
  worker_slot_state_t state;
  uint64_t generation;
  int joining;
  ts_worker_wake_fn wake_fn;
  void *wake_arg;
  atomic_int cancel_requested;
  ts_worker_input_t input;
  ts_worker_result_t result;
  ts_worker_result_t *parts;
  size_t credits;
  size_t remaining;
} worker_slot_t;

typedef struct {
  size_t slot;
  size_t part;
  size_t offset;
  size_t count;
} worker_dispatch_t;

typedef struct {
  uint64_t hash;
  char *key;
  size_t key_size;
  int ast;
  toad_script_module_t *module;
} worker_cache_entry_t;

typedef struct {
  worker_cache_entry_t entries[TS_WORKER_CACHE_ENTRIES];
  size_t count;
  size_t bytes;
} worker_cache_t;

struct ts_worker_pool_s {
  sync_mutex_t mutex;
  sync_cond_t work;
  sync_cond_t changed;
  sync_thread_t *threads;
  worker_slot_t *slots;
  worker_dispatch_t *queue;
  size_t capacity;
  size_t queue_head;
  size_t queue_count;
  size_t thread_count;
  size_t started;
  size_t next_slot;
  size_t occupied;
  int closing;
  toad_script_status_t startup_status;
  ts_host_value_limits_t limits;
  size_t arena_trim_bytes;
  atomic_uint_least64_t compile_attempts;
  atomic_uint_least64_t cache_hits;
  atomic_uint_least64_t cache_evictions;
};

/* Script tickets fit in an int64 and are unique across live contexts. */
static atomic_uint_least64_t next_worker_ticket = 1;
static SALTS_THREAD_LOCAL int worker_thread;

static uint64_t worker_ticket(void) {
  uint_least64_t ticket = atomic_load_explicit(&next_worker_ticket, memory_order_relaxed);
  while (ticket <= INT64_MAX) {
    if (atomic_compare_exchange_weak_explicit(&next_worker_ticket, &ticket, ticket + 1,
                                              memory_order_relaxed, memory_order_relaxed))
      return ticket;
  }
  return 0;
}

static void worker_take_wake_locked(worker_slot_t *slot, ts_worker_wake_fn *fn_out,
                                    void **arg_out) {
  *fn_out = slot->wake_fn;
  *arg_out = slot->wake_arg;
  slot->wake_fn = NULL;
}

static const char *worker_stop_reason(const worker_slot_t *slot) {
  if (atomic_load_explicit(&slot->cancel_requested, memory_order_acquire))
    return "Worker cancelled";
  uint64_t deadline_ms = slot->input.request.deadline_ms;
  if (deadline_ms && monotonic_ms() >= deadline_ms)
    return "Worker timed out";
  return NULL;
}

static int worker_interrupt(void *data) {
  return worker_stop_reason(data) != NULL;
}

static void worker_get_error(ts_worker_result_t *out, const toad_script_result_t *result,
                             const char *description) {
  toad_script_error_info_t error;
  if (toad_script_result_get_error(result, &error) != TOAD_SCRIPT_STATUS_OK) {
    snprintf(out->message, sizeof(out->message), "%s", description);
    return;
  }
  out->error_code = error.error_code;
  out->phase = error.phase;
  out->cause_code = error.cause_code;
  out->line = error.line;
  out->column = error.column;
  size_t size = error.message.size;
  if (size >= sizeof(out->message)) size = sizeof(out->message) - 1;
  if (size && error.message.data) memcpy(out->message, error.message.data, size);
}

static uint64_t worker_code_hash(vstr key) {
  uint64_t hash = UINT64_C(14695981039346656037);
  for (size_t i = 0; i < key.len; ++i) {
    hash ^= (unsigned char)key.data[i];
    hash *= UINT64_C(1099511628211);
  }
  return hash;
}

static void worker_destroy_module(toad_script_module_t *module, toad_script_result_t *result) {
  if (toad_script_module_destroy(module, result) != TOAD_SCRIPT_STATUS_OK) abort();
}

static void worker_cache_drop_last(worker_cache_t *cache, toad_script_result_t *result) {
  worker_cache_entry_t *entry = &cache->entries[--cache->count];
  worker_destroy_module(entry->module, result);
  free(entry->key);
  cache->bytes -= entry->key_size;
}

static ts_host_value_limits_t worker_request_limits(const ts_worker_pool_t *pool,
                                                    const ts_worker_request_t *request) {
  ts_host_value_limits_t limits = pool->limits;
  if (request->max_payload_bytes && request->max_payload_bytes < limits.max_bytes)
    limits.max_bytes = request->max_payload_bytes;
  return limits;
}

static void worker_trim_idle(ts_worker_pool_t *pool, worker_cache_t *cache,
                             toad_script_ctx_t *ctx, toad_script_result_t *result) {
  size_t limit = pool->arena_trim_bytes;
  if (mem_pool_total_allocated(&result->view_arena) >= limit) {
    if (ts_host_result_reset_checked(result) != TOAD_SCRIPT_STATUS_OK) abort();
    mem_trim(&result->view_arena);
  }
  if (mem_pool_total_allocated(&ctx->scratch_arena) >= limit) {
    mem_reset(&ctx->scratch_arena);
    mem_trim(&ctx->scratch_arena);
  }
  size_t used = cache->bytes;
  for (size_t i = 0; i < cache->count && used < limit; ++i) {
    size_t bytes = mem_pool_total_allocated(cache->entries[i].module->ast->arena);
    if (bytes >= limit - used) {
      used = limit;
      break;
    }
    used += bytes;
  }
  if (used < limit) return;
  while (cache->count) {
    worker_cache_drop_last(cache, result);
    atomic_fetch_add_explicit(&pool->cache_evictions, 1, memory_order_relaxed);
  }
}

static toad_script_status_t worker_compile(ts_worker_pool_t *pool, worker_cache_t *cache,
                                            toad_script_ctx_t *ctx, toad_script_result_t *result,
                                            ts_worker_input_t *input, worker_slot_t *slot,
                                            int shared_ast,
                                            toad_script_module_t **out,
                                            int *out_cached) {
  int ast = input->ast != NULL;
  vstr key = ast ? input->code_key :
      vstr_from_buf(input->request.source.data, input->request.source.size);
  int eligible = key.len <= TS_WORKER_CACHE_KEY_BYTES;
  uint64_t hash = eligible ? worker_code_hash(key) : 0;
  if (eligible) {
    for (size_t i = 0; i < cache->count; ++i) {
      worker_cache_entry_t entry = cache->entries[i];
      if (entry.hash != hash || entry.ast != ast || entry.key_size != key.len ||
          memcmp(entry.key, key.data, key.len) != 0) continue;
      memmove(cache->entries + 1, cache->entries, i * sizeof(entry));
      cache->entries[0] = entry;
      atomic_fetch_add_explicit(&pool->cache_hits, 1, memory_order_relaxed);
      *out = entry.module;
      *out_cached = 1;
      return TOAD_SCRIPT_STATUS_OK;
    }
  }

  toad_script_module_options_t options;
  toad_script_module_options_init(&options);
  options.flags = TOAD_SCRIPT_MODULE_EXPLICIT_CALLS;
  options.max_imports = 0;
  atomic_fetch_add_explicit(&pool->compile_attempts, 1, memory_order_relaxed);
  toad_script_module_t *module = NULL;
  toad_node_t *copy = NULL;
  toad_node_t **module_ast = ast ? &input->ast : NULL;
  if (ast && shared_ast) {
    ts_host_value_limits_t limits = worker_request_limits(pool, &input->request);
    toad_script_status_t status = ts_worker_clone_ast(input->ast, &limits, &copy);
    if (status != TOAD_SCRIPT_STATUS_OK) return status;
    module_ast = &copy;
  }
  toad_script_status_t status = ts_host_module_compile_worker(
      ctx, input->request.source, module_ast, &options, worker_interrupt, slot, result, &module);
  if (copy) toad_free(copy);
  if (status != TOAD_SCRIPT_STATUS_OK) return status;

  if (eligible) {
    char *key_copy = malloc(key.len);
    if (!key_copy) {
      worker_destroy_module(module, result);
      return TOAD_SCRIPT_STATUS_OUT_OF_MEMORY;
    }
    memcpy(key_copy, key.data, key.len);
    while (cache->count == TS_WORKER_CACHE_ENTRIES ||
           key.len > TS_WORKER_CACHE_KEY_BYTES - cache->bytes) {
      worker_cache_drop_last(cache, result);
      atomic_fetch_add_explicit(&pool->cache_evictions, 1, memory_order_relaxed);
    }
    memmove(cache->entries + 1, cache->entries, cache->count * sizeof(cache->entries[0]));
    cache->entries[0] = (worker_cache_entry_t){hash, key_copy, key.len, ast, module};
    ++cache->count;
    cache->bytes += key.len;
  }
  *out = module;
  *out_cached = eligible;
  return TOAD_SCRIPT_STATUS_OK;
}

static toad_script_status_t worker_call_map(toad_script_instance_t *instance,
                                             toad_script_export_handle_t handle,
                                             toad_script_result_t *result,
                                             const ts_worker_input_t *input,
                                             const worker_dispatch_t *dispatch,
                                             const toad_script_call_options_t *call_options,
                                             const ts_host_value_limits_t *limits,
                                             ts_worker_payload_t **out) {
  ts_host_value_limits_t remaining = *limits;
  ts_worker_payload_t *payload;
  toad_script_value_view_t *items;
  toad_script_status_t status = ts_worker_output_array(dispatch->count, &remaining, &payload, &items);
  if (status != TOAD_SCRIPT_STATUS_OK) return status;
  const mem_buffer_t *numbers = input->payload->numbers;
  for (size_t i = 0; i < dispatch->count; ++i) {
    size_t index = dispatch->offset + i;
    toad_script_value_view_t numeric = {.kind = TOAD_SCRIPT_VALUE_NUMBER};
    const toad_script_value_view_t *arg;
    if (numbers) {
      memcpy(&numeric.as.number, numbers->data + index * sizeof(double), sizeof(double));
      arg = &numeric;
    } else {
      arg = &input->request.arguments.items[index];
    }
    status = toad_script_instance_call(instance, handle, arg, 1, call_options, result);
    if (status != TOAD_SCRIPT_STATUS_OK) break;
    toad_script_value_view_t value;
    status = toad_script_result_get_value(result, &value);
    if (status != TOAD_SCRIPT_STATUS_OK) break;
    status = ts_host_clone_value_view_bounded(&payload->arena, &value, &remaining, &items[i]);
    if (status != TOAD_SCRIPT_STATUS_OK) break;
  }
  if (status == TOAD_SCRIPT_STATUS_OK) *out = payload;
  else ts_worker_payload_destroy(payload);
  return status;
}

static toad_script_status_t worker_call(toad_script_module_t *module,
                                         toad_script_result_t *result,
                                         const ts_worker_input_t *input,
                                         const ts_host_value_limits_t *limits,
                                         worker_slot_t *slot,
                                         const worker_dispatch_t *dispatch,
                                         ts_worker_payload_t **out,
                                         toad_script_instance_t **instance,
                                         const char **description) {
  const ts_worker_request_t *request = &input->request;
  toad_script_instance_options_t options;
  toad_script_instance_options_init(&options);
  options.mode = request->mode;
  if (options.max_recursion > TS_WORKER_MAX_RECURSION)
    options.max_recursion = TS_WORKER_MAX_RECURSION;
  if (options.max_value_depth > limits->max_depth) options.max_value_depth = limits->max_depth;
  if (options.max_value_nodes > limits->max_nodes) options.max_value_nodes = limits->max_nodes;
  if (options.max_result_bytes > limits->max_bytes) options.max_result_bytes = limits->max_bytes;
  if (request->max_instance_bytes && options.max_retained_bytes > request->max_instance_bytes)
    options.max_retained_bytes = request->max_instance_bytes;
  if (options.max_stack_bytes > options.max_retained_bytes)
    options.max_stack_bytes = options.max_retained_bytes;

  toad_script_call_options_t call_options;
  toad_script_call_options_init(&call_options);
  call_options.max_result_bytes = options.max_result_bytes;
  call_options.interrupt = worker_interrupt;
  call_options.interrupt_user_data = slot;

  *description = "worker instance creation failed";
  if (worker_interrupt(slot)) return TOAD_SCRIPT_STATUS_INTERRUPTED;
  toad_script_status_t status = ts_host_instance_create_worker(module, &options, &call_options,
                                                               result, instance);
  if (status != TOAD_SCRIPT_STATUS_OK) return status;

  toad_script_export_handle_t handle;
  *description = "worker entry resolution failed";
  status = toad_script_instance_resolve_export(*instance, request->entry, result, &handle);
  if (status != TOAD_SCRIPT_STATUS_OK) return status;

  *description = "worker entry call failed";
  if (worker_interrupt(slot)) return TOAD_SCRIPT_STATUS_INTERRUPTED;
  if (dispatch)
    return worker_call_map(*instance, handle, result, input, dispatch, &call_options, limits, out);
  status = toad_script_instance_call(*instance, handle, request->arguments.items,
                                      request->arguments.count, &call_options, result);
  if (status != TOAD_SCRIPT_STATUS_OK) return status;

  *description = "worker result transfer failed";
  toad_script_value_view_t value;
  status = toad_script_result_get_value(result, &value);
  if (status != TOAD_SCRIPT_STATUS_OK) return status;
  return ts_worker_encode_output(&value, limits, out);
}

static ts_worker_result_t worker_execute(ts_worker_pool_t *pool, worker_cache_t *cache,
                                         toad_script_ctx_t *ctx, toad_script_result_t *result,
                                         ts_worker_input_t *input,
                                         worker_slot_t *slot,
                                         const worker_dispatch_t *dispatch) {
  toad_script_module_t *module = NULL;
  toad_script_instance_t *instance = NULL;
  int cached = 0;
  ts_worker_result_t outcome = {0};
  const char *description = "worker module compilation failed";
  outcome.status = worker_compile(pool, cache, ctx, result, input, slot, dispatch != NULL,
                                  &module, &cached);
  if (outcome.status == TOAD_SCRIPT_STATUS_OK) {
    ts_host_value_limits_t limits = worker_request_limits(pool, &input->request);
    outcome.status = worker_call(module, result, input, &limits, slot, dispatch,
                                  &outcome.payload, &instance, &description);
  }
  if (outcome.status != TOAD_SCRIPT_STATUS_OK) {
    worker_get_error(&outcome, result, description);
    if (outcome.status == TOAD_SCRIPT_STATUS_PARSE_ERROR) {
      const char *message = toad_script_get_error(ctx);
      if (*message) snprintf(outcome.message, sizeof(outcome.message), "%s", message);
    }
  }

  /* These handles were created and used synchronously on this thread. Failure
   * to destroy either is a lifecycle invariant violation. */
  if (instance && toad_script_instance_destroy(instance, result) != TOAD_SCRIPT_STATUS_OK) abort();
  if (module && !cached) worker_destroy_module(module, result);
  worker_trim_idle(pool, cache, ctx, result);
  return outcome;
}

static ts_worker_result_t worker_finish_map(ts_worker_result_t *parts, size_t count,
                                            const ts_host_value_limits_t *limits) {
  ts_worker_result_t result = {0};
  for (size_t i = 0; i < count; ++i) {
    if (parts[i].status != TOAD_SCRIPT_STATUS_OK) {
      result = parts[i];
      parts[i].payload = NULL;
      break;
    }
  }
  if (result.status == TOAD_SCRIPT_STATUS_OK) {
    result.status = ts_worker_merge_arrays(parts, count, limits, &result.payload);
    if (result.status != TOAD_SCRIPT_STATUS_OK) {
      const char *message = result.status == TOAD_SCRIPT_STATUS_LIMIT_EXCEEDED ?
          "Worker map results exceeded transfer budget" : "Worker map result assembly failed";
      snprintf(result.message, sizeof(result.message), "%s", message);
    }
  }
  for (size_t i = 0; i < count; ++i) ts_worker_result_dispose(&parts[i]);
  free(parts);
  return result;
}

static void worker_main(void *argument) {
  ts_worker_pool_t *pool = argument;
  worker_thread = 1;
  toad_script_ctx_t *ctx = ts_script_init_worker();
  toad_script_result_t *result = NULL;
  worker_cache_t cache = {0};
  toad_script_status_t startup = ctx ? toad_script_result_create(ctx, &result)
                                     : TOAD_SCRIPT_STATUS_HOST_ERROR;
  sync_mutex_lock(&pool->mutex);
  if (startup != TOAD_SCRIPT_STATUS_OK && pool->startup_status == TOAD_SCRIPT_STATUS_OK)
    pool->startup_status = startup;
  ++pool->started;
  sync_cond_broadcast(&pool->changed);

  if (startup == TOAD_SCRIPT_STATUS_OK) {
    for (;;) {
      while (!pool->queue_count && !pool->closing)
        sync_cond_wait(&pool->work, &pool->mutex);
      if (!pool->queue_count) break;
      worker_dispatch_t dispatch = pool->queue[pool->queue_head];
      pool->queue_head = (pool->queue_head + 1) % pool->capacity;
      --pool->queue_count;
      worker_slot_t *slot = &pool->slots[dispatch.slot];
      slot->state = WORKER_SLOT_RUNNING;
      ts_worker_input_t input = slot->input;
      ts_worker_result_t *parts = slot->parts;
      size_t credits = slot->credits;
      sync_mutex_unlock(&pool->mutex);

      ts_worker_result_t outcome = {0};
      const char *stopped = worker_stop_reason(slot);
      if (!stopped) {
        outcome = worker_execute(pool, &cache, ctx, result, &input, slot, parts ? &dispatch : NULL);
      } else {
        outcome.status = TOAD_SCRIPT_STATUS_INTERRUPTED;
        outcome.phase = TOAD_SCRIPT_ERROR_PHASE_INTERRUPT;
        snprintf(outcome.message, sizeof(outcome.message), "%s", stopped);
      }
      if (parts) {
        sync_mutex_lock(&pool->mutex);
        parts[dispatch.part] = outcome;
        int last_part = --slot->remaining == 0;
        sync_mutex_unlock(&pool->mutex);
        if (!last_part) {
          /* The dispatch loop owns the pool mutex at its next iteration. */
          sync_mutex_lock(&pool->mutex);
          continue;
        }
        ts_host_value_limits_t limits = worker_request_limits(pool, &input.request);
        outcome = worker_finish_map(parts, credits, &limits);
      }
      ts_worker_input_dispose(&input);

      sync_mutex_lock(&pool->mutex);
      stopped = worker_stop_reason(slot);
      if (stopped) {
        ts_worker_result_dispose(&outcome);
        outcome.status = TOAD_SCRIPT_STATUS_INTERRUPTED;
        outcome.phase = TOAD_SCRIPT_ERROR_PHASE_INTERRUPT;
        snprintf(outcome.message, sizeof(outcome.message), "%s", stopped);
      }
      slot->input = (ts_worker_input_t){0};
      slot->parts = NULL;
      slot->result = outcome;
      slot->state = WORKER_SLOT_DONE;
      ts_worker_wake_fn wake_fn = NULL;
      void *wake_arg = NULL;
      worker_take_wake_locked(slot, &wake_fn, &wake_arg);
      sync_cond_broadcast(&pool->changed);
      if (wake_fn) {
        sync_mutex_unlock(&pool->mutex);
        wake_fn(wake_arg);
        sync_mutex_lock(&pool->mutex);
      }
    }
  }
  sync_mutex_unlock(&pool->mutex);
  while (cache.count) worker_cache_drop_last(&cache, result);
  if (result) toad_script_result_destroy(result);
  if (ctx) toad_script_free(ctx);
  worker_thread = 0;
}

static int worker_config_valid(const ts_worker_pool_config_t *config) {
  return config && config->workers > 0 && config->workers <= TS_WORKER_MAX_THREADS &&
         config->capacity > 0 && config->capacity <= TS_WORKER_MAX_SLOTS &&
         config->max_payload_bytes > 0 && config->max_payload_bytes <= TS_WORKER_MAX_PAYLOAD_BYTES &&
         config->max_value_nodes > 0 && config->max_value_nodes <= TS_WORKER_MAX_VALUE_NODES &&
         config->max_value_depth > 0 && config->max_value_depth <= TS_WORKER_MAX_VALUE_DEPTH;
}

toad_script_status_t ts_worker_pool_create(const ts_worker_pool_config_t *config,
                                          ts_worker_pool_t **out_pool) {
  if (!out_pool || !worker_config_valid(config)) return TOAD_SCRIPT_STATUS_INVALID_ARGUMENT;
  if (worker_thread) return TOAD_SCRIPT_STATUS_INVALID_STATE;
  ts_worker_pool_t *pool = calloc(1, sizeof(*pool));
  if (!pool) return TOAD_SCRIPT_STATUS_OUT_OF_MEMORY;

  sync_mutex_init(&pool->mutex);
  sync_cond_init(&pool->work);
  sync_cond_init(&pool->changed);
  pool->capacity = config->capacity;
  pool->arena_trim_bytes = config->arena_trim_bytes ? config->arena_trim_bytes
                                                   : TS_WORKER_ARENA_TRIM_BYTES;
  atomic_init(&pool->compile_attempts, 0);
  atomic_init(&pool->cache_hits, 0);
  atomic_init(&pool->cache_evictions, 0);
  pool->limits = (ts_host_value_limits_t){config->max_value_depth, config->max_value_nodes,
                                         config->max_payload_bytes};
  pool->threads = calloc(config->workers, sizeof(*pool->threads));
  pool->slots = calloc(config->capacity, sizeof(*pool->slots));
  pool->queue = calloc(config->capacity, sizeof(*pool->queue));
  if (!pool->threads || !pool->slots || !pool->queue) {
    ts_worker_pool_destroy(pool);
    return TOAD_SCRIPT_STATUS_OUT_OF_MEMORY;
  }
  for (size_t i = 0; i < pool->capacity; ++i) atomic_init(&pool->slots[i].cancel_requested, 0);
  for (; pool->thread_count < config->workers; ++pool->thread_count) {
    if (sync_thread_create(&pool->threads[pool->thread_count], worker_main, pool) != 0) {
      ts_worker_pool_destroy(pool);
      return TOAD_SCRIPT_STATUS_HOST_ERROR;
    }
  }

  sync_mutex_lock(&pool->mutex);
  while (pool->started < pool->thread_count)
    sync_cond_wait(&pool->changed, &pool->mutex);
  toad_script_status_t status = pool->startup_status;
  sync_mutex_unlock(&pool->mutex);
  if (status != TOAD_SCRIPT_STATUS_OK) {
    ts_worker_pool_destroy(pool);
    return status;
  }
  *out_pool = pool;
  return TOAD_SCRIPT_STATUS_OK;
}

static void worker_pool_close(ts_worker_pool_t *pool, int cancel) {
  if (!pool) return;
  sync_mutex_lock(&pool->mutex);
  pool->closing = 1;
  if (cancel) {
    for (size_t i = 0; i < pool->capacity; ++i) {
      worker_slot_t *slot = &pool->slots[i];
      if (slot->state == WORKER_SLOT_QUEUED || slot->state == WORKER_SLOT_RUNNING)
        atomic_store_explicit(&slot->cancel_requested, 1, memory_order_release);
    }
  }
  sync_cond_broadcast(&pool->work);
  sync_mutex_unlock(&pool->mutex);
}

void ts_worker_pool_close(ts_worker_pool_t *pool) { worker_pool_close(pool, 0); }

void ts_worker_pool_shutdown(ts_worker_pool_t *pool) { worker_pool_close(pool, 1); }

void ts_worker_pool_destroy(ts_worker_pool_t *pool) {
  if (!pool) return;
  ts_worker_pool_close(pool);
  for (size_t i = 0; i < pool->thread_count; ++i) {
    if (sync_thread_join(&pool->threads[i]) != 0) abort();
  }
  if (pool->slots) {
    for (size_t i = 0; i < pool->capacity; ++i)
      ts_worker_result_dispose(&pool->slots[i].result);
  }
  sync_cond_destroy(&pool->changed);
  sync_cond_destroy(&pool->work);
  sync_mutex_destroy(&pool->mutex);
  free(pool->queue);
  free(pool->slots);
  free(pool->threads);
  free(pool);
}

static worker_slot_t *worker_reserve_slot(ts_worker_pool_t *pool, size_t *out_index) {
  for (size_t i = 0; i < pool->capacity; ++i) {
    size_t index = (pool->next_slot + i) % pool->capacity;
    worker_slot_t *slot = &pool->slots[index];
    if (slot->state == WORKER_SLOT_EMPTY) {
      uint64_t ticket = worker_ticket();
      if (!ticket) return NULL;
      slot->generation = ticket;
      slot->state = WORKER_SLOT_RESERVED;
      pool->next_slot = (index + 1) % pool->capacity;
      *out_index = index;
      return slot;
    }
  }
  return NULL;
}

static toad_script_status_t worker_submit(ts_worker_pool_t *pool,
                                          const ts_worker_request_t *request,
                                          const ts_worker_map_options_t *map,
                                          ts_worker_handle_t *out_handle) {
  if (!pool || !request || !out_handle) return TOAD_SCRIPT_STATUS_INVALID_ARGUMENT;
  size_t count = 0;
  size_t chunk_size = 0;
  size_t credits = 1;
  if (map) {
    if (!request->ast || (map->numeric_count && (!map->numeric_items || request->arguments.count)))
      return TOAD_SCRIPT_STATUS_INVALID_ARGUMENT;
    count = map->numeric_count ? map->numeric_count : request->arguments.count;
    if (count >= pool->limits.max_nodes) return TOAD_SCRIPT_STATUS_LIMIT_EXCEEDED;
    chunk_size = map->chunk_size;
    if (!chunk_size) chunk_size = count ? 1 + (count - 1) / pool->thread_count : 1;
    if (count) credits = 1 + (count - 1) / chunk_size;
  }

  sync_mutex_lock(&pool->mutex);
  if (pool->closing) {
    sync_mutex_unlock(&pool->mutex);
    return TOAD_SCRIPT_STATUS_INVALID_STATE;
  }
  if (credits > pool->capacity - pool->occupied) {
    sync_mutex_unlock(&pool->mutex);
    return TOAD_SCRIPT_STATUS_LIMIT_EXCEEDED;
  }
  size_t index;
  worker_slot_t *slot = worker_reserve_slot(pool, &index);
  if (slot) {
    slot->credits = credits;
    pool->occupied += credits;
  }
  sync_mutex_unlock(&pool->mutex);
  if (!slot) return TOAD_SCRIPT_STATUS_LIMIT_EXCEEDED;

  ts_worker_input_t input = {0};
  ts_worker_result_t *parts = map ? calloc(credits, sizeof(*parts)) : NULL;
  ts_host_value_limits_t limits = worker_request_limits(pool, request);
  toad_script_status_t status = !map || parts ?
      ts_worker_encode_input(request, map, &limits, &input) :
      TOAD_SCRIPT_STATUS_OUT_OF_MEMORY;
  sync_mutex_lock(&pool->mutex);
  if (status == TOAD_SCRIPT_STATUS_OK && pool->closing) status = TOAD_SCRIPT_STATUS_INVALID_STATE;
  if (status != TOAD_SCRIPT_STATUS_OK) {
    slot->state = WORKER_SLOT_EMPTY;
    slot->credits = 0;
    pool->occupied -= credits;
    sync_mutex_unlock(&pool->mutex);
    ts_worker_input_dispose(&input);
    free(parts);
    return status;
  }

  slot->input = input;
  slot->parts = parts;
  slot->remaining = credits;
  atomic_store_explicit(&slot->cancel_requested, 0, memory_order_relaxed);
  slot->state = WORKER_SLOT_QUEUED;
  size_t offset = 0;
  for (size_t i = 0; i < credits; ++i) {
    size_t tail = (pool->queue_head + pool->queue_count) % pool->capacity;
    size_t chunk_count = count - offset;
    if (chunk_count > chunk_size) chunk_count = chunk_size;
    pool->queue[tail] = (worker_dispatch_t){index, i, offset, chunk_count};
    offset += chunk_count;
    ++pool->queue_count;
  }
  *out_handle = (ts_worker_handle_t){pool, index, slot->generation};
  if (credits > 1) sync_cond_broadcast(&pool->work);
  else sync_cond_signal(&pool->work);
  sync_mutex_unlock(&pool->mutex);
  return TOAD_SCRIPT_STATUS_OK;
}

toad_script_status_t ts_worker_submit(ts_worker_pool_t *pool,
                                     const ts_worker_request_t *request,
                                     ts_worker_handle_t *out_handle) {
  return worker_submit(pool, request, NULL, out_handle);
}

toad_script_status_t ts_worker_submit_map(ts_worker_pool_t *pool,
                                         const ts_worker_request_t *request,
                                         const ts_worker_map_options_t *options,
                                         ts_worker_handle_t *out_handle) {
  if (!options) return TOAD_SCRIPT_STATUS_INVALID_ARGUMENT;
  return worker_submit(pool, request, options, out_handle);
}

static int worker_handle_valid(ts_worker_pool_t *pool, ts_worker_handle_t handle) {
  return pool && handle.owner == pool && handle.slot < pool->capacity && handle.generation;
}

static worker_slot_t *worker_find_slot_locked(ts_worker_pool_t *pool, ts_worker_handle_t handle) {
  worker_slot_t *slot = &pool->slots[handle.slot];
  if (slot->generation != handle.generation || slot->state == WORKER_SLOT_EMPTY ||
      slot->state == WORKER_SLOT_RESERVED) return NULL;
  return slot;
}

static void worker_take_result_locked(ts_worker_pool_t *pool, worker_slot_t *slot,
                                      ts_worker_result_t *out) {
  *out = slot->result;
  slot->result = (ts_worker_result_t){0};
  slot->joining = 0;
  slot->state = WORKER_SLOT_EMPTY;
  pool->occupied -= slot->credits;
  slot->credits = 0;
}

toad_script_status_t ts_worker_join(ts_worker_pool_t *pool, ts_worker_handle_t handle,
                                   ts_worker_result_t *out_result) {
  if (!worker_handle_valid(pool, handle) || !out_result)
    return TOAD_SCRIPT_STATUS_INVALID_ARGUMENT;
  sync_mutex_lock(&pool->mutex);
  worker_slot_t *slot = worker_find_slot_locked(pool, handle);
  if (!slot || slot->joining) {
    sync_mutex_unlock(&pool->mutex);
    return slot ? TOAD_SCRIPT_STATUS_INVALID_STATE : TOAD_SCRIPT_STATUS_NOT_FOUND;
  }
  slot->joining = 1;
  while (slot->state != WORKER_SLOT_DONE)
    sync_cond_wait(&pool->changed, &pool->mutex);
  worker_take_result_locked(pool, slot, out_result);
  sync_mutex_unlock(&pool->mutex);
  return TOAD_SCRIPT_STATUS_OK;
}

toad_script_status_t ts_worker_find(ts_worker_pool_t *pool, uint64_t ticket,
                                   ts_worker_handle_t *out_handle) {
  if (!pool || !ticket || !out_handle) return TOAD_SCRIPT_STATUS_INVALID_ARGUMENT;
  sync_mutex_lock(&pool->mutex);
  for (size_t i = 0; i < pool->capacity; ++i) {
    ts_worker_handle_t handle = {pool, i, ticket};
    if (worker_find_slot_locked(pool, handle)) {
      *out_handle = handle;
      sync_mutex_unlock(&pool->mutex);
      return TOAD_SCRIPT_STATUS_OK;
    }
  }
  sync_mutex_unlock(&pool->mutex);
  return TOAD_SCRIPT_STATUS_NOT_FOUND;
}

toad_script_status_t ts_worker_cancel(ts_worker_pool_t *pool, ts_worker_handle_t handle,
                                     int *out_requested) {
  if (!worker_handle_valid(pool, handle) || !out_requested)
    return TOAD_SCRIPT_STATUS_INVALID_ARGUMENT;
  sync_mutex_lock(&pool->mutex);
  worker_slot_t *slot = worker_find_slot_locked(pool, handle);
  if (!slot) {
    sync_mutex_unlock(&pool->mutex);
    return TOAD_SCRIPT_STATUS_NOT_FOUND;
  }
  *out_requested = slot->state != WORKER_SLOT_DONE &&
      !atomic_exchange_explicit(&slot->cancel_requested, 1, memory_order_acq_rel);
  sync_mutex_unlock(&pool->mutex);
  return TOAD_SCRIPT_STATUS_OK;
}

toad_script_status_t ts_worker_await_begin(ts_worker_pool_t *pool, ts_worker_handle_t handle,
                                          ts_worker_wake_fn wake_fn, void *wake_arg) {
  if (!worker_handle_valid(pool, handle) || !wake_fn)
    return TOAD_SCRIPT_STATUS_INVALID_ARGUMENT;
  int already_done = 0;
  sync_mutex_lock(&pool->mutex);
  worker_slot_t *slot = worker_find_slot_locked(pool, handle);
  if (!slot || slot->joining) {
    sync_mutex_unlock(&pool->mutex);
    return slot ? TOAD_SCRIPT_STATUS_INVALID_STATE : TOAD_SCRIPT_STATUS_NOT_FOUND;
  }
  slot->joining = 1;
  slot->wake_arg = wake_arg;
  if (slot->state == WORKER_SLOT_DONE) {
    slot->wake_fn = NULL;
    already_done = 1;
  } else {
    slot->wake_fn = wake_fn;
  }
  sync_mutex_unlock(&pool->mutex);
  if (already_done) wake_fn(wake_arg);
  return TOAD_SCRIPT_STATUS_OK;
}

toad_script_status_t ts_worker_await_finish(ts_worker_pool_t *pool, ts_worker_handle_t handle,
                                           void *wake_arg, ts_worker_result_t *out) {
  if (!worker_handle_valid(pool, handle)) return TOAD_SCRIPT_STATUS_INVALID_ARGUMENT;
  sync_mutex_lock(&pool->mutex);
  worker_slot_t *slot = worker_find_slot_locked(pool, handle);
  if (!slot || !slot->joining || slot->wake_arg != wake_arg) {
    sync_mutex_unlock(&pool->mutex);
    return TOAD_SCRIPT_STATUS_INVALID_STATE;
  }
  slot->wake_fn = NULL;
  slot->wake_arg = NULL;
  slot->joining = 0;
  toad_script_status_t status = TOAD_SCRIPT_STATUS_OK;
  if (out) {
    if (slot->state != WORKER_SLOT_DONE) status = TOAD_SCRIPT_STATUS_INVALID_STATE;
    else worker_take_result_locked(pool, slot, out);
  }
  sync_mutex_unlock(&pool->mutex);
  return status;
}

toad_script_status_t ts_worker_result_get_value(const ts_worker_result_t *result,
                                               toad_script_value_view_t *out_value) {
  if (!result || !out_value) return TOAD_SCRIPT_STATUS_INVALID_ARGUMENT;
  if (!result->payload) return TOAD_SCRIPT_STATUS_INVALID_STATE;
  *out_value = result->payload->value;
  return TOAD_SCRIPT_STATUS_OK;
}

void ts_worker_result_dispose(ts_worker_result_t *result) {
  if (!result) return;
  ts_worker_payload_destroy(result->payload);
  *result = (ts_worker_result_t){0};
}

void ts_worker_cache_stats(const ts_worker_pool_t *pool, ts_worker_cache_stats_t *out) {
  out->compile_attempts = atomic_load_explicit(&pool->compile_attempts, memory_order_relaxed);
  out->cache_hits = atomic_load_explicit(&pool->cache_hits, memory_order_relaxed);
  out->cache_evictions = atomic_load_explicit(&pool->cache_evictions, memory_order_relaxed);
}
