#ifndef TOAD_SCRIPT_WORKER_POOL_H
#define TOAD_SCRIPT_WORKER_POOL_H

#include <toad/script.h>
#include <toad/types.h>

typedef struct ts_worker_pool_s ts_worker_pool_t;
typedef struct ts_worker_payload_s ts_worker_payload_t;

typedef struct {
  size_t workers;
  size_t capacity;          /* Includes unconsumed terminal jobs. */
  size_t max_payload_bytes; /* Per input or output, excluding allocator metadata. */
  size_t max_value_nodes;
  uint32_t max_value_depth;
  size_t arena_trim_bytes;  /* Zero uses the default idle watermark. */
} ts_worker_pool_config_t;

typedef struct {
  toad_script_string_view_t source;
  toad_script_string_view_t entry;
  toad_script_array_view_t arguments;
  toad_script_execution_mode_t mode;
  const toad_node_t *ast; /* Optional borrowed function snapshot instead of source. */
  uint64_t deadline_ms;   /* Absolute monotonic deadline, or zero. */
  size_t max_payload_bytes; /* Optional per-request ceiling within the pool limit. */
  size_t max_instance_bytes; /* Zero uses the Host default. */
} ts_worker_request_t;

typedef struct {
  const double *numeric_items; /* Optional dense snapshot instead of arguments. */
  size_t numeric_count;
  size_t chunk_size; /* Zero lets the pool choose. */
} ts_worker_map_options_t;

typedef struct {
  const ts_worker_pool_t *owner;
  size_t slot;
  uint64_t generation;
} ts_worker_handle_t;

typedef struct {
  toad_script_status_t status;
  toad_script_error_phase_t phase;
  int32_t error_code;
  int32_t cause_code;
  uint32_t line;
  uint32_t column;
  char message[256];
  ts_worker_payload_t *payload;
} ts_worker_result_t;

typedef struct {
  uint64_t compile_attempts;
  uint64_t cache_hits;
  uint64_t cache_evictions;
} ts_worker_cache_stats_t;

toad_script_status_t ts_worker_pool_create(const ts_worker_pool_config_t *config,
                                          ts_worker_pool_t **out_pool);

/* Concurrent submitters may call close. Close drains all published jobs. */
void ts_worker_pool_close(ts_worker_pool_t *pool);

/* Stops admission and requests cancellation of all unfinished published jobs. */
void ts_worker_pool_shutdown(ts_worker_pool_t *pool);

/* Called by the owner after all external submitters and joiners exit.
 * Outstanding handles are invalidated. Results already joined remain owned
 * by their callers and do not depend on the lifetime of the pool. */
void ts_worker_pool_destroy(ts_worker_pool_t *pool);

/* Source and arguments are borrowed only for this call. */
toad_script_status_t ts_worker_submit(ts_worker_pool_t *pool,
                                     const ts_worker_request_t *request,
                                     ts_worker_handle_t *out_handle);
toad_script_status_t ts_worker_submit_map(ts_worker_pool_t *pool,
                                         const ts_worker_request_t *request,
                                         const ts_worker_map_options_t *options,
                                         ts_worker_handle_t *out_handle);

/* Synchronous and single-consumer. A successful join consumes the handle even
 * when the job failed. Pass a fresh result or one that has been disposed. */
toad_script_status_t ts_worker_join(ts_worker_pool_t *pool, ts_worker_handle_t handle,
                                   ts_worker_result_t *out_result);

toad_script_status_t ts_worker_find(ts_worker_pool_t *pool, uint64_t ticket,
                                   ts_worker_handle_t *out_handle);
toad_script_status_t ts_worker_cancel(ts_worker_pool_t *pool, ts_worker_handle_t handle,
                                     int *out_requested);

typedef void (*ts_worker_wake_fn)(void *user_data);

/* Registers a non-blocking completion callback on handle. If the worker job is
 * already DONE, wake_fn(wake_arg) is invoked immediately before returning OK.
 * Passing NULL for out to finish relinquishes the join claim after cancellation
 * without consuming the job. */
toad_script_status_t ts_worker_await_begin(ts_worker_pool_t *pool, ts_worker_handle_t handle,
                                          ts_worker_wake_fn wake_fn, void *wake_arg);
toad_script_status_t ts_worker_await_finish(ts_worker_pool_t *pool, ts_worker_handle_t handle,
                                           void *wake_arg, ts_worker_result_t *out);

/* A returned view remains valid until disposal of its result. */
toad_script_status_t ts_worker_result_get_value(const ts_worker_result_t *result,
                                               toad_script_value_view_t *out_value);
void ts_worker_result_dispose(ts_worker_result_t *result);
void ts_worker_cache_stats(const ts_worker_pool_t *pool, ts_worker_cache_stats_t *out);

#endif
