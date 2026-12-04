#include "task.h"
#include <toad/engine.h>
#include <toad/grammar.h>
#include "threads/threads.h"
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { TS_TASK_MAX_CAPACITY = 65536, TS_TASK_ERROR_SIZE = 256 };
#define TS_TASK_MAGIC UINT64_C(0x54535441534B4A4F)
#define TS_TASK_MAX_SLEEP_MS ((uint64_t)UINT_MAX - 1U)
#define TS_TASK_U64_EXCLUSIVE_LIMIT 18446744073709551616.0

typedef enum {
  TS_TASK_EMPTY = 0,
  TS_TASK_RESERVED,
  TS_TASK_SCHEDULED,
  TS_TASK_RUNNING,
  TS_TASK_WAITING,
  TS_TASK_CANCELLING,
  TS_TASK_COMPLETED,
  TS_TASK_FAILED,
  TS_TASK_CANCELLED,
  TS_TASK_RELEASING
} ts_task_state_t;

typedef struct ts_task_join_waiter_s {
  coro_executor_await_t await_handle;
  struct ts_task_join_waiter_s *next;
} ts_task_join_waiter_t;

typedef struct ts_task_job_s {
  uint64_t magic;
  struct ts_task_scheduler_s *scheduler;
  int64_t id;
  ts_task_state_t state;
  int active;
  int in_flight;
  int cancelled;
  int await_active;
  int native_failed;
  int auto_release;
  int async_claimed;
  int env_initialized;
  size_t readers;
  coro_executor_await_t await_handle;
  ts_task_join_waiter_t *join_waiters;
  toad_value_t callback;
  toad_value_t result;
  toad_env_t env;
  ts_task_completion_fn completion;
  void *completion_arg;
  char error[TS_TASK_ERROR_SIZE];
} ts_task_job_t;

struct ts_task_scheduler_s {
  toad_script_ctx_t *ctx;
  sync_mutex_t mutex;
  sync_cond_t changed;
  ts_task_job_t *jobs;
  size_t capacity;
  size_t active_count;
  int64_t next_id;
  int closing;
};

static SALTS_THREAD_LOCAL ts_task_job_t *ts_task_current_job;
static const char async_handle_type[] = "AsyncHandle";
static atomic_uint_least64_t next_async_ticket = 1;

/* Negative registry ids separate language handles from numeric task ids. */
static int64_t async_id(void) {
  uint_least64_t ticket = atomic_load_explicit(&next_async_ticket, memory_order_relaxed);
  while (ticket <= INT64_MAX) {
    if (atomic_compare_exchange_weak_explicit(&next_async_ticket, &ticket, ticket + 1,
                                              memory_order_relaxed, memory_order_relaxed))
      return -(int64_t)ticket;
  }
  return 0;
}

int ts_async_is_handle(toad_value_t value) {
  return value.type == TOAD_VAL_ENUM && value.data.enum_val.value < 0 &&
         value.data.enum_val.type_name.len == sizeof(async_handle_type) - 1 &&
         value.data.enum_val.type_name.data &&
         memcmp(value.data.enum_val.type_name.data, async_handle_type,
                sizeof(async_handle_type) - 1) == 0;
}

static int terminal(ts_task_state_t s) {
  return s == TS_TASK_COMPLETED || s == TS_TASK_FAILED || s == TS_TASK_CANCELLED;
}

static const char *state_name(ts_task_state_t s) {
  static const char *const names[] = {
      "invalid",  "reserved",  "scheduled", "running",   "waiting",
      "cancelling", "completed", "failed",  "cancelled", "invalid"};
  return (size_t)s < sizeof(names) / sizeof(names[0]) ? names[s] : "invalid";
}

static void copy_error(char *dst, size_t size, const char *msg) {
  if (dst && size) snprintf(dst, size, "%s", msg ? msg : "");
}

static void ctx_error(toad_script_ctx_t *ctx, toad_script_error_code_t code, const char *msg) {
  ctx->error_code = code;
  copy_error(ctx->error_msg, sizeof(ctx->error_msg), msg);
}

static ts_task_job_t *current_job(toad_script_ctx_t *ctx) {
  return ts_task_current_job && ts_task_current_job->scheduler->ctx == ctx ? ts_task_current_job
                                                                           : NULL;
}

toad_env_t *ts_task_execution_env(toad_script_ctx_t *ctx) {
  ts_task_job_t *job = current_job(ctx);
  return job && job->env_initialized ? &job->env : &ctx->env;
}

static toad_value_t fail_task(toad_script_ctx_t *ctx, toad_script_error_code_t code,
                              const char *msg) {
  ts_task_job_t *job = current_job(ctx);
  toad_env_t *env = ts_task_execution_env(ctx);
  if (job) {
    job->native_failed = 1;
    copy_error(job->error, sizeof(job->error), msg);
  } else {
    ctx_error(ctx, code, msg);
  }
  env->aborted = 1;
  copy_error(env->error_msg, sizeof(env->error_msg), msg);
  return toad_val_num(0);
}

static int as_u64(toad_value_t v, uint64_t *out) {
  if (v.type == TOAD_VAL_INTEGER && v.data.integer >= 0) {
    *out = (uint64_t)v.data.integer;
    return 0;
  }
  if (v.type == TOAD_VAL_NUMBER && isfinite(v.data.number) && v.data.number >= 0 &&
      floor(v.data.number) == v.data.number &&
      v.data.number < TS_TASK_U64_EXCLUSIVE_LIMIT) {
    *out = (uint64_t)v.data.number;
    return 0;
  }
  return -1;
}

static int as_id(toad_value_t v, int64_t *out) {
  uint64_t n = 0;
  if (as_u64(v, &n) || !n || n > (uint64_t)INT64_MAX) return -1;
  *out = (int64_t)n;
  return 0;
}

static ts_task_job_t *find_locked(ts_task_scheduler_t *s, int64_t id) {
  for (size_t i = 0; i < s->capacity; ++i) {
    if (s->jobs[i].id == id && s->jobs[i].state != TS_TASK_EMPTY &&
        s->jobs[i].state != TS_TASK_RELEASING)
      return &s->jobs[i];
  }
  return NULL;
}

static void deactivate_locked(ts_task_scheduler_t *s, ts_task_job_t *j) {
  if (j->active) {
    j->active = 0;
    if (s->active_count) s->active_count--;
  }
}

static void release_callback(ts_task_job_t *j) {
  if (j->callback.type == TOAD_VAL_FUNCTION && j->callback.ownership == TOAD_VALUE_OWNED &&
      j->callback.data.function.closure_env) {
    toad_env_release(j->callback.data.function.closure_env);
    j->callback.data.function.closure_env = NULL;
    j->callback.ownership = TOAD_VALUE_BORROWED;
  }
  memset(&j->callback, 0, sizeof(j->callback));
}

static void retain_callback(ts_task_job_t *j) {
  if (j->callback.type == TOAD_VAL_FUNCTION && j->callback.data.function.closure_env) {
    toad_env_retain(j->callback.data.function.closure_env);
    j->callback.ownership = TOAD_VALUE_OWNED;
  }
}

static void reset_job_payloads(ts_task_job_t *j) {
  if (j->env_initialized) {
    toad_value_destroy(&j->result);
    toad_env_free(&j->env);
    j->env_initialized = 0;
  } else {
    toad_value_destroy(&j->result);
  }
  release_callback(j);
}

static void clear_job_header_locked(ts_task_job_t *j) {
  ts_task_scheduler_t *s = j->scheduler;
  memset(j, 0, sizeof(*j));
  j->magic = TS_TASK_MAGIC;
  j->scheduler = s;
  j->state = TS_TASK_EMPTY;
}

static void init_env(ts_task_job_t *j, toad_script_ctx_t *c) {
  toad_env_init_child(&j->env, &c->env);
  j->env.eval_node = c->env.eval_node;
  j->env.exec_script_body = c->env.exec_script_body;
  j->env.max_recursion = c->env.max_recursion;
  j->env.max_loop_iterations = c->env.max_loop_iterations;
  j->env.max_nodes = c->env.max_nodes;
  j->env.max_external_value_bytes = c->memory_policy.max_external_value_bytes;
}

static void attach_closure(toad_script_ctx_t *c, toad_value_t cb) {
  toad_env_t *r = cb.data.function.closure_env;
  if (!r) return;
  while (r->parent && r->parent != &c->env) r = r->parent;
  if (r != &c->env && !r->parent) r->parent = &c->env;
}

static void capture_error(toad_env_t *e, char *dst, size_t size) {
  if (e->error_msg[0]) copy_error(dst, size, e->error_msg);
  else copy_error(dst, size, "task callback failed");
}

static int is_cancelled(ts_task_job_t *j) {
  int r;
  sync_mutex_lock(&j->scheduler->mutex);
  r = j->cancelled;
  sync_mutex_unlock(&j->scheduler->mutex);
  return r;
}

static int request_cancel_locked(ts_task_job_t *j, coro_executor_await_t *wake_out, int *wake_flag) {
  *wake_flag = 0;
  if (!j || j->state == TS_TASK_EMPTY || j->state == TS_TASK_RELEASING || terminal(j->state) ||
      j->cancelled) {
    return SALTS_EALREADY;
  }
  j->cancelled = 1;
  if (j->state != TS_TASK_RESERVED) j->state = TS_TASK_CANCELLING;
  if (j->await_active) {
    *wake_out = j->await_handle;
    *wake_flag = 1;
  }
  return SALTS_OK;
}

static int request_cancel_by_id(ts_task_scheduler_t *s, int64_t id) {
  coro_executor_await_t handle = {0};
  int wake = 0;
  int rc;
  if (!s) return SALTS_EINVAL;
  sync_mutex_lock(&s->mutex);
  ts_task_job_t *j = find_locked(s, id);
  rc = j ? request_cancel_locked(j, &handle, &wake) : SALTS_EALREADY;
  sync_mutex_unlock(&s->mutex);
  if (wake) (void)coro_executor_await_complete(s->ctx->executor, handle, SALTS_ECANCELED);
  return rc;
}

static size_t task_job_bytes(const ts_task_job_t *j) {
  size_t env_bytes;
  size_t res_bytes;
  if (!j || !j->env_initialized || j->state == TS_TASK_RELEASING || j->state == TS_TASK_RESERVED)
    return 0;
  env_bytes = toad_env_retained_bytes(&j->env);
  res_bytes = toad_value_retained_bytes(&j->result);
  if (env_bytes == SIZE_MAX || res_bytes > SIZE_MAX - env_bytes) return SIZE_MAX;
  return env_bytes + res_bytes;
}

static void finish(ts_task_job_t *j, int forced) {
  ts_task_scheduler_t *s = j->scheduler;
  toad_script_ctx_t *c = s->ctx;
  int cancelled = forced || is_cancelled(j);
  int failed = j->native_failed || j->env.aborted || j->env.flow != toad_FLOW_NORMAL;
  ts_task_join_waiter_t *waiters = NULL;
  ts_task_completion_fn done = NULL;
  void *done_arg = NULL;
  char err[TS_TASK_ERROR_SIZE];

  if (cancelled) copy_error(j->error, sizeof(j->error), "task was cancelled");
  else if (failed && !j->error[0]) capture_error(&j->env, j->error, sizeof(j->error));

  release_callback(j);

  sync_mutex_lock(&s->mutex);
  j->await_active = 0;
  j->state = cancelled ? TS_TASK_CANCELLED : (failed ? TS_TASK_FAILED : TS_TASK_COMPLETED);
  waiters = j->join_waiters;
  j->join_waiters = NULL;
  done = j->completion;
  done_arg = j->completion_arg;
  copy_error(err, sizeof(err), j->error);
  sync_mutex_unlock(&s->mutex);

  /* Wake every join waiter now that this slot is in a terminal state.
   * Each waiter node lives on a suspended coroutine stack on this same shard,
   * so nodes remain valid until their coroutines are resumed after this call. */
  while (waiters) {
    ts_task_join_waiter_t *next = waiters->next;
    coro_executor_await_t h = waiters->await_handle;
    waiters->next = NULL;
    (void)coro_executor_await_complete(c->executor, h, SALTS_OK);
    waiters = next;
  }

  if (done) done(c, cancelled, err, done_arg);
}

static void run_task(coro_t *co, void *arg) {
  ts_task_job_t *j = (ts_task_job_t *)arg;
  toad_script_ctx_t *c;
  size_t used;
  (void)co;
  if (!j || !j->scheduler) return;
  c = j->scheduler->ctx;
  ts_task_current_job = j;

  sync_mutex_lock(&j->scheduler->mutex);
  if (j->scheduler->closing || atomic_load_explicit(&c->closing, memory_order_acquire) ||
      j->cancelled || j->state != TS_TASK_SCHEDULED) {
    j->cancelled = 1;
    sync_mutex_unlock(&j->scheduler->mutex);
    finish(j, 1);
    ts_task_current_job = NULL;
    return;
  }
  j->state = TS_TASK_RUNNING;
  sync_mutex_unlock(&j->scheduler->mutex);

  ts_env_lock(c);
  j->env.aborted = 0;
  j->env.flow = toad_FLOW_NORMAL;
  j->env.curr_nodes = 0;
  j->env.curr_loop_iterations = 0;
  j->env.curr_recursion = 0;
  j->env.error_msg[0] = '\0';
  j->result = toad_call_function_value(j->callback, 0, NULL, &j->env);
  used = task_job_bytes(j);
  if (used == SIZE_MAX || used > c->memory_policy.max_task_bytes) {
    j->native_failed = 1;
    j->env.aborted = 1;
    copy_error(j->error, sizeof(j->error), "task result exceeded the configured memory quota");
  }
  toad_env_sweep_closures(&c->env);
  ts_env_unlock(c);

  finish(j, 0);
  ts_task_current_job = NULL;
}

static void cancel_task(void *arg, int status) {
  ts_task_job_t *j = (ts_task_job_t *)arg;
  (void)status;
  if (!j || !j->scheduler) return;
  ts_task_current_job = j;
  sync_mutex_lock(&j->scheduler->mutex);
  j->cancelled = 1;
  sync_mutex_unlock(&j->scheduler->mutex);
  finish(j, 1);
  ts_task_current_job = NULL;
}

static void task_finalize(void *arg) {
  ts_task_job_t *j = (ts_task_job_t *)arg;
  ts_task_scheduler_t *s;
  int drop;
  if (!j || !j->scheduler) return;
  s = j->scheduler;

  sync_mutex_lock(&s->mutex);
  drop = j->auto_release;
  if (drop) j->state = TS_TASK_RELEASING;
  sync_mutex_unlock(&s->mutex);

  if (drop) {
    reset_job_payloads(j);
    sync_mutex_lock(&s->mutex);
    deactivate_locked(s, j);
    clear_job_header_locked(j);
    sync_mutex_unlock(&s->mutex);
    return;
  }

  sync_mutex_lock(&s->mutex);
  j->in_flight = 0;
  deactivate_locked(s, j);
  if (j->id < 0) sync_cond_broadcast(&s->changed);
  sync_mutex_unlock(&s->mutex);
}

static int spawn_task(toad_script_ctx_t *c, toad_value_t cb, ts_task_completion_fn done,
                      void *done_arg, int drop, int64_t id, int64_t *out) {
  ts_task_scheduler_t *s = c ? c->task_scheduler : NULL;
  ts_task_job_t *j = NULL;
  coro_executor_task_t task;
  int rc;

  if (!s || !c->executor) {
    fail_task(c, TOAD_SCRIPT_ERROR_STATE, "task.spawn: executor is unavailable");
    return -1;
  }

  sync_mutex_lock(&s->mutex);
  if (s->closing || atomic_load_explicit(&c->closing, memory_order_acquire)) {
    sync_mutex_unlock(&s->mutex);
    fail_task(c, TOAD_SCRIPT_ERROR_STATE, "task.spawn: context is closing");
    return -1;
  }
  for (size_t i = 0; i < s->capacity; ++i) {
    if (s->jobs[i].state == TS_TASK_EMPTY && !s->jobs[i].in_flight && s->jobs[i].readers == 0) {
      j = &s->jobs[i];
      j->state = TS_TASK_RESERVED;
      break;
    }
  }
  if (!j) {
    sync_mutex_unlock(&s->mutex);
    fail_task(c, TOAD_SCRIPT_ERROR_STATE,
              "task.spawn: registry capacity exhausted; release completed tasks");
    return -1;
  }
  if (id == 0) {
    if (s->next_id == INT64_MAX) s->next_id = 0;
    id = ++s->next_id;
  }
  j->id = id;
  j->callback = cb;
  retain_callback(j);
  j->completion = done;
  j->completion_arg = done_arg;
  j->auto_release = drop;
  j->result = toad_val_num(0);
  j->active = 1;
  j->in_flight = 1;
  j->cancelled = 0;
  j->await_active = 0;
  j->native_failed = 0;
  j->env_initialized = 0;
  j->readers = 0;
  j->join_waiters = NULL;
  j->error[0] = '\0';
  s->active_count++;
  *out = id;
  sync_mutex_unlock(&s->mutex);

  /* Slot stays RESERVED with in_flight == 1 while initializing private env. */
  attach_closure(c, cb);
  init_env(j, c);

  sync_mutex_lock(&s->mutex);
  j->env_initialized = 1;
  if (!j->cancelled) j->state = TS_TASK_SCHEDULED;
  sync_mutex_unlock(&s->mutex);

  task = (coro_executor_task_t){run_task, cancel_task, task_finalize, j};
  rc = coro_executor_try_submit_to(c->executor, 0, &task);
  if (rc == SALTS_OK) return 0;

  /* Submission rejected: no executor callback will run. Clean up before freeing slot. */
  sync_mutex_lock(&s->mutex);
  j->state = TS_TASK_RELEASING;
  sync_mutex_unlock(&s->mutex);
  reset_job_payloads(j);
  sync_mutex_lock(&s->mutex);
  deactivate_locked(s, j);
  clear_job_header_locked(j);
  sync_mutex_unlock(&s->mutex);

  fail_task(c, rc == SALTS_ENOMEM ? TOAD_SCRIPT_ERROR_OOM : TOAD_SCRIPT_ERROR_STATE,
            rc == SALTS_ENOBUFS ? "task.spawn: executor queue is full"
                                : "task.spawn: executor rejected the task");
  return -1;
}

static int wait_for(ts_task_job_t *j, uint32_t ms) {
  toad_script_ctx_t *c = j->scheduler->ctx;
  coro_executor_await_t h = {0};
  int status = 0;
  int rc;
  int cancelled;
  size_t saved_lock;

  if (!ms) {
    saved_lock = ts_env_suspend_unlock(c);
    ts_task_current_job = NULL;
    rc = coro_executor_yield();
    ts_task_current_job = j;
    ts_env_resume_lock(c, saved_lock);
    return rc ? rc : (is_cancelled(j) ? SALTS_ECANCELED : SALTS_OK);
  }

  rc = coro_executor_await_begin(&h);
  if (rc) return rc;

  sync_mutex_lock(&j->scheduler->mutex);
  j->await_handle = h;
  j->await_active = 1;
  j->state = j->cancelled ? TS_TASK_CANCELLING : TS_TASK_WAITING;
  cancelled = j->cancelled;
  sync_mutex_unlock(&j->scheduler->mutex);

  if (cancelled) (void)coro_executor_await_complete(c->executor, h, SALTS_ECANCELED);

  saved_lock = ts_env_suspend_unlock(c);
  ts_task_current_job = NULL;
  rc = coro_executor_await_for(h, ms, &status);
  ts_task_current_job = j;
  ts_env_resume_lock(c, saved_lock);

  sync_mutex_lock(&j->scheduler->mutex);
  j->await_active = 0;
  if (!terminal(j->state) && !j->cancelled) j->state = TS_TASK_RUNNING;
  cancelled = j->cancelled;
  sync_mutex_unlock(&j->scheduler->mutex);

  return rc ? rc : (cancelled || status == SALTS_ECANCELED ? SALTS_ECANCELED : SALTS_OK);
}

int ts_task_wait_await(toad_script_ctx_t *ctx, coro_executor_await_t await, int *status) {
  ts_task_job_t *job = current_job(ctx);
  int cancelled = 0;
  if (job) {
    sync_mutex_lock(&job->scheduler->mutex);
    job->await_handle = await;
    job->await_active = 1;
    cancelled = job->cancelled;
    job->state = cancelled ? TS_TASK_CANCELLING : TS_TASK_WAITING;
    sync_mutex_unlock(&job->scheduler->mutex);
  }
  if (cancelled) (void)coro_executor_await_complete(ctx->executor, await, SALTS_ECANCELED);
  size_t depth = ts_env_suspend_unlock(ctx);
  ts_task_current_job = NULL;
  int rc = coro_executor_await(await, status);
  ts_task_current_job = job;
  ts_env_resume_lock(ctx, depth);
  if (job) {
    sync_mutex_lock(&job->scheduler->mutex);
    job->await_active = 0;
    cancelled = job->cancelled;
    if (!cancelled) job->state = TS_TASK_RUNNING;
    sync_mutex_unlock(&job->scheduler->mutex);
  }
  return rc == SALTS_OK && cancelled ? SALTS_ECANCELED : rc;
}

static toad_value_t fn_spawn(size_t n, toad_value_t *a, toad_env_t *e, void *d) {
  toad_script_ctx_t *c = (toad_script_ctx_t *)d;
  int64_t id = 0;
  (void)e;
  if (n != 1 || a[0].type != TOAD_VAL_FUNCTION)
    return fail_task(c, TOAD_SCRIPT_ERROR_ARGUMENT, "task.spawn: expected one function argument");
  return spawn_task(c, a[0], NULL, NULL, 0, 0, &id) ? toad_val_num(0) : toad_val_int(id);
}

static toad_value_t async_throw(toad_env_t *env, const char *message) {
  toad_value_t error = { .type = TOAD_VAL_NULL };
  copy_error(env->error_msg, sizeof(env->error_msg), message);
  if (toad_value_copy_to_env(toad_val_str(vstr_from_cstr(message)), env, &error) != 0) {
    env->aborted = 1;
    return toad_val_num(0);
  }
  toad_value_destroy(&env->error_value);
  env->error_value = error;
  env->flow = toad_FLOW_THROW;
  return toad_val_num(0);
}

static toad_value_t fn_async_submit(size_t n, toad_value_t *a, toad_env_t *env, void *data) {
  toad_script_ctx_t *ctx = data;
  if (n != 1 || a[0].type != TOAD_VAL_FUNCTION || !a[0].data.function.closure_env)
    return async_throw(env, "async: failed to capture function body");
  if (toad_env_retained_bytes(a[0].data.function.closure_env) > ctx->memory_policy.max_task_bytes)
    return async_throw(env, "async: function capture exceeds task memory quota");
  int64_t id = async_id();
  if (id == 0) return async_throw(env, "async: handle space exhausted");
  if (spawn_task(ctx, a[0], NULL, NULL, 0, id, &id) != 0) {
    /* spawn_task reports into the root or current task environment. The call
     * frame must also carry the failure through ordinary function dispatch. */
    env->aborted = 1;
    copy_error(env->error_msg, sizeof(env->error_msg), ts_task_execution_env(ctx)->error_msg);
    return toad_val_num(0);
  }
  return toad_val_enum(vstr_from_cstr(async_handle_type), (vstr){0}, id, 0);
}

static toad_value_t fn_yield(size_t n, toad_value_t *a, toad_env_t *e, void *d) {
  toad_script_ctx_t *c = (toad_script_ctx_t *)d;
  ts_task_job_t *j = current_job(c);
  size_t saved_lock;
  int rc;
  (void)a;
  (void)e;
  if (n) return fail_task(c, TOAD_SCRIPT_ERROR_ARGUMENT, "task.yield: expected no arguments");
  if (!j)
    return fail_task(c, TOAD_SCRIPT_ERROR_STATE,
                     "task.yield: may only be called from task.spawn callback");
  if (is_cancelled(j)) return fail_task(c, TOAD_SCRIPT_ERROR_CANCELLED, "task was cancelled");
  saved_lock = ts_env_suspend_unlock(c);
  ts_task_current_job = NULL;
  rc = coro_executor_yield();
  ts_task_current_job = j;
  ts_env_resume_lock(c, saved_lock);
  if (rc != SALTS_OK)
    return fail_task(c, TOAD_SCRIPT_ERROR_STATE, "task.yield: executor yield failed");
  return is_cancelled(j) ? fail_task(c, TOAD_SCRIPT_ERROR_CANCELLED, "task was cancelled")
                         : toad_val_num(0);
}

static toad_value_t fn_sleep(size_t n, toad_value_t *a, toad_env_t *e, void *d) {
  toad_script_ctx_t *c = (toad_script_ctx_t *)d;
  ts_task_job_t *j = current_job(c);
  uint64_t ms = 0;
  int rc;
  (void)e;
  if (n != 1 || as_u64(a[0], &ms) || ms > TS_TASK_MAX_SLEEP_MS)
    return fail_task(c, TOAD_SCRIPT_ERROR_ARGUMENT,
                     "task.sleep: expected milliseconds between 0 and 4294967294");
  if (!j)
    return fail_task(c, TOAD_SCRIPT_ERROR_STATE,
                     "task.sleep: may only be called from task.spawn callback");
  rc = wait_for(j, (uint32_t)ms);
  return rc == SALTS_OK
             ? toad_val_num(0)
             : fail_task(c,
                         rc == SALTS_ECANCELED ? TOAD_SCRIPT_ERROR_CANCELLED
                                               : TOAD_SCRIPT_ERROR_STATE,
                         rc == SALTS_ECANCELED ? "task was cancelled"
                                               : "task.sleep: executor await failed");
}

static toad_value_t fn_status(size_t n, toad_value_t *a, toad_env_t *e, void *d) {
  toad_script_ctx_t *c = (toad_script_ctx_t *)d;
  int64_t id = 0;
  const char *r = "invalid";
  (void)e;
  if (n != 1 || as_id(a[0], &id))
    return fail_task(c, TOAD_SCRIPT_ERROR_ARGUMENT, "task.status: expected a positive task id");
  sync_mutex_lock(&c->task_scheduler->mutex);
  ts_task_job_t *j = find_locked(c->task_scheduler, id);
  if (j) r = state_name(j->state);
  sync_mutex_unlock(&c->task_scheduler->mutex);
  return toad_val_str(vstr_from_cstr(r));
}

static toad_value_t fn_result(size_t n, toad_value_t *a, toad_env_t *e, void *d) {
  toad_script_ctx_t *c = (toad_script_ctx_t *)d;
  ts_task_scheduler_t *s = c->task_scheduler;
  int64_t id = 0;
  toad_value_t v;
  (void)e;
  if (n != 1 || as_id(a[0], &id))
    return fail_task(c, TOAD_SCRIPT_ERROR_ARGUMENT, "task.result: expected a positive task id");
  sync_mutex_lock(&s->mutex);
  ts_task_job_t *j = find_locked(s, id);
  if (!j || j->state != TS_TASK_COMPLETED) {
    sync_mutex_unlock(&s->mutex);
    return fail_task(c, TOAD_SCRIPT_ERROR_STATE, "task.result: task is not complete");
  }
  j->readers++;
  sync_mutex_unlock(&s->mutex);

  v = toad_value_clone_to_env(j->result, ts_task_execution_env(c));

  sync_mutex_lock(&s->mutex);
  if (j->readers) j->readers--;
  sync_mutex_unlock(&s->mutex);
  return v;
}

static void unlink_join_waiter_locked(ts_task_job_t *target, ts_task_join_waiter_t *waiter) {
  ts_task_join_waiter_t **link = &target->join_waiters;
  while (*link) {
    if (*link == waiter) {
      *link = waiter->next;
      waiter->next = NULL;
      return;
    }
    link = &(*link)->next;
  }
}

toad_value_t ts_async_await(toad_script_ctx_t *ctx, toad_env_t *env, toad_value_t handle) {
  ts_task_scheduler_t *s = ctx->task_scheduler;
  int on_executor = ctx->executor && coro_executor_current() == ctx->executor;
  if (!s) return async_throw(env, "await: executor is unavailable");

  sync_mutex_lock(&s->mutex);
  ts_task_job_t *target = find_locked(s, handle.data.enum_val.value);
  if (!target || target == current_job(ctx) || target->async_claimed) {
    sync_mutex_unlock(&s->mutex);
    return async_throw(env, "await: invalid, consumed, or already awaited AsyncHandle");
  }
  target->async_claimed = 1;

  if (target->in_flight && on_executor) {
    coro_executor_await_t await;
    int status = SALTS_OK;
    if (coro_executor_await_begin(&await) != SALTS_OK) {
      target->async_claimed = 0;
      sync_mutex_unlock(&s->mutex);
      return async_throw(env, "await: executor cannot reserve a suspension");
    }
    ts_task_join_waiter_t waiter = {await, target->join_waiters};
    target->join_waiters = &waiter;
    sync_mutex_unlock(&s->mutex);
    int rc = ts_task_wait_await(ctx, await, &status);
    sync_mutex_lock(&s->mutex);
    unlink_join_waiter_locked(target, &waiter);
    if (rc != SALTS_OK || status != SALTS_OK) {
      target->async_claimed = 0;
      sync_mutex_unlock(&s->mutex);
      return async_throw(env, "await: task wait interrupted");
    }
  } else if (target->in_flight) {
    ctx->waiting_for_async = 1;
    size_t depth = ts_env_suspend_unlock(ctx);
    while (target->in_flight) sync_cond_wait(&s->changed, &s->mutex);
    sync_mutex_unlock(&s->mutex);
    ts_env_resume_lock(ctx, depth);
    ctx->waiting_for_async = 0;
    sync_mutex_lock(&s->mutex);
  }

  ts_task_state_t state = target->state;
  target->state = TS_TASK_RELEASING;
  sync_mutex_unlock(&s->mutex);
  toad_value_t result = toad_val_num(0);
  if (state == TS_TASK_COMPLETED) {
    result = toad_value_clone_to_env(target->result, env);
  } else if (state == TS_TASK_FAILED && target->env.flow == toad_FLOW_THROW &&
             !target->env.aborted) {
    toad_value_destroy(&env->error_value);
    env->error_value = toad_value_clone_to_env(target->env.error_value, env);
    env->flow = toad_FLOW_THROW;
    env->error_line = target->env.error_line;
    env->error_column = target->env.error_column;
    copy_error(env->error_msg, sizeof(env->error_msg), target->error);
  } else {
    result = async_throw(env, target->error);
  }
  reset_job_payloads(target);
  sync_mutex_lock(&s->mutex);
  clear_job_header_locked(target);
  sync_mutex_unlock(&s->mutex);
  return result;
}

static toad_value_t fn_join(size_t n, toad_value_t *a, toad_env_t *e, void *d) {
  toad_script_ctx_t *c = (toad_script_ctx_t *)d;
  ts_task_scheduler_t *s = c->task_scheduler;
  ts_task_job_t *self = current_job(c);
  int64_t id = 0;
  (void)e;
  if (n != 1 || as_id(a[0], &id))
    return fail_task(c, TOAD_SCRIPT_ERROR_ARGUMENT, "task.join: expected a positive task id");
  if (!self)
    return fail_task(c, TOAD_SCRIPT_ERROR_STATE,
                     "task.join: may only be called from task.spawn callback");

  for (;;) {
    coro_executor_await_t h = {0};
    ts_task_join_waiter_t waiter = {0};
    ts_task_job_t *target = NULL;
    int status = 0;
    int rc;
    int self_cancelled = 0;
    size_t saved_lock;

    rc = coro_executor_await_begin(&h);
    if (rc != SALTS_OK)
      return fail_task(c, TOAD_SCRIPT_ERROR_STATE, "task.join: executor await failed");

    sync_mutex_lock(&s->mutex);
    target = find_locked(s, id);
    if (!target || target == self) {
      sync_mutex_unlock(&s->mutex);
      (void)coro_executor_await_abort(h);
      return fail_task(c, TOAD_SCRIPT_ERROR_ARGUMENT, "task.join: invalid task id");
    }
    if (self->cancelled) {
      sync_mutex_unlock(&s->mutex);
      (void)coro_executor_await_abort(h);
      return fail_task(c, TOAD_SCRIPT_ERROR_CANCELLED, "task was cancelled");
    }
    if (terminal(target->state)) {
      ts_task_state_t target_state = target->state;
      char err[TS_TASK_ERROR_SIZE];
      if (target_state == TS_TASK_COMPLETED) {
        target->readers++;
        sync_mutex_unlock(&s->mutex);
        (void)coro_executor_await_abort(h);
        toad_value_t v = toad_value_clone_to_env(target->result, &self->env);
        sync_mutex_lock(&s->mutex);
        if (target->readers) target->readers--;
        sync_mutex_unlock(&s->mutex);
        return v;
      }
      copy_error(err, sizeof(err), target->error[0] ? target->error : "task was cancelled");
      sync_mutex_unlock(&s->mutex);
      (void)coro_executor_await_abort(h);
      return fail_task(c,
                       target_state == TS_TASK_CANCELLED ? TOAD_SCRIPT_ERROR_CANCELLED
                                                         : TOAD_SCRIPT_ERROR_RUNTIME,
                       err);
    }

    waiter.await_handle = h;
    waiter.next = target->join_waiters;
    target->join_waiters = &waiter;
    self->await_handle = h;
    self->await_active = 1;
    self->state = TS_TASK_WAITING;
    sync_mutex_unlock(&s->mutex);

    saved_lock = ts_env_suspend_unlock(c);
    ts_task_current_job = NULL;
    rc = coro_executor_await(h, &status);
    ts_task_current_job = self;
    ts_env_resume_lock(c, saved_lock);

    sync_mutex_lock(&s->mutex);
    self->await_active = 0;
    if (!terminal(self->state) && !self->cancelled) self->state = TS_TASK_RUNNING;
    if (target->id == id) unlink_join_waiter_locked(target, &waiter);
    self_cancelled = self->cancelled;
    sync_mutex_unlock(&s->mutex);

    if (rc != SALTS_OK)
      return fail_task(c, TOAD_SCRIPT_ERROR_STATE, "task.join: executor await failed");
    if (self_cancelled || status == SALTS_ECANCELED)
      return fail_task(c, TOAD_SCRIPT_ERROR_CANCELLED, "task was cancelled");
  }
}

static toad_value_t fn_cancel(size_t n, toad_value_t *a, toad_env_t *e, void *d) {
  toad_script_ctx_t *c = (toad_script_ctx_t *)d;
  int64_t id = 0;
  (void)e;
  if (n == 1 && ts_async_is_handle(a[0])) id = a[0].data.enum_val.value;
  else if (n != 1 || as_id(a[0], &id))
    return fail_task(c, TOAD_SCRIPT_ERROR_ARGUMENT, "task.cancel: expected a task id or AsyncHandle");
  return toad_val_bool(request_cancel_by_id(c->task_scheduler, id) == SALTS_OK);
}

static toad_value_t fn_release(size_t n, toad_value_t *a, toad_env_t *e, void *d) {
  toad_script_ctx_t *c = (toad_script_ctx_t *)d;
  ts_task_scheduler_t *s = c->task_scheduler;
  int64_t id = 0;
  (void)e;
  if (n == 1 && ts_async_is_handle(a[0])) id = a[0].data.enum_val.value;
  else if (n != 1 || as_id(a[0], &id))
    return fail_task(c, TOAD_SCRIPT_ERROR_ARGUMENT, "task.release: expected a task id or AsyncHandle");

  sync_mutex_lock(&s->mutex);
  ts_task_job_t *j = find_locked(s, id);
  if (!j || !terminal(j->state) || j->in_flight || j->readers != 0 ||
      j->join_waiters != NULL || j->async_claimed) {
    sync_mutex_unlock(&s->mutex);
    return toad_val_bool(0);
  }
  j->state = TS_TASK_RELEASING;
  sync_mutex_unlock(&s->mutex);

  reset_job_payloads(j);

  sync_mutex_lock(&s->mutex);
  clear_job_header_locked(j);
  sync_mutex_unlock(&s->mutex);
  return toad_val_bool(1);
}

static toad_value_t fn_active(size_t n, toad_value_t *a, toad_env_t *e, void *d) {
  toad_script_ctx_t *c = (toad_script_ctx_t *)d;
  (void)a;
  (void)e;
  return n ? fail_task(c, TOAD_SCRIPT_ERROR_ARGUMENT, "task.active_count: expected no arguments")
           : toad_val_int((int64_t)toad_script_task_active_count(c));
}

int ts_task_scheduler_init(toad_script_ctx_t *c, size_t cap) {
  ts_task_scheduler_t *s;
  if (!c || !cap || cap > TS_TASK_MAX_CAPACITY) return -1;
  s = (ts_task_scheduler_t *)calloc(1, sizeof(*s));
  if (!s) return -1;
  s->jobs = (ts_task_job_t *)calloc(cap, sizeof(*s->jobs));
  if (!s->jobs) {
    free(s);
    return -1;
  }
  s->ctx = c;
  s->capacity = cap;
  sync_mutex_init(&s->mutex);
  sync_cond_init(&s->changed);
  for (size_t i = 0; i < cap; ++i) {
    s->jobs[i].magic = TS_TASK_MAGIC;
    s->jobs[i].scheduler = s;
  }
  c->task_scheduler = s;
  return 0;
}

void ts_task_scheduler_shutdown(toad_script_ctx_t *c) {
  ts_task_scheduler_t *s;
  if (!c || !c->task_scheduler) return;
  s = c->task_scheduler;
  sync_mutex_lock(&s->mutex);
  s->closing = 1;
  for (size_t i = 0; i < s->capacity; ++i) {
    coro_executor_await_t h = {0};
    int wake = 0;
    (void)request_cancel_locked(&s->jobs[i], &h, &wake);
    if (wake) {
      sync_mutex_unlock(&s->mutex);
      (void)coro_executor_await_complete(c->executor, h, SALTS_ECANCELED);
      sync_mutex_lock(&s->mutex);
    }
  }
  sync_mutex_unlock(&s->mutex);
}

void ts_task_scheduler_destroy(toad_script_ctx_t *c) {
  ts_task_scheduler_t *s;
  if (!c || !c->task_scheduler) return;
  s = c->task_scheduler;
  for (size_t i = 0; i < s->capacity; ++i) {
    reset_job_payloads(&s->jobs[i]);
    clear_job_header_locked(&s->jobs[i]);
  }
  sync_cond_destroy(&s->changed);
  sync_mutex_destroy(&s->mutex);
  free(s->jobs);
  free(s);
  c->task_scheduler = NULL;
}

void ts_task_register_functions(toad_script_ctx_t *c) {
  toad_env_register_func(&c->env, TOAD_ASYNC_SUBMIT_NAME, fn_async_submit, c);
  toad_env_register_func(&c->env, "task.spawn", fn_spawn, c);
  toad_env_register_func(&c->env, "task.yield", fn_yield, c);
  toad_env_register_func(&c->env, "task.sleep", fn_sleep, c);
  toad_env_register_func(&c->env, "task.join", fn_join, c);
  toad_env_register_func(&c->env, "task.status", fn_status, c);
  toad_env_register_func(&c->env, "task.result", fn_result, c);
  toad_env_register_func(&c->env, "task.cancel", fn_cancel, c);
  toad_env_register_func(&c->env, "task.release", fn_release, c);
  toad_env_register_func(&c->env, "task.active_count", fn_active, c);
}

int ts_task_spawn_managed(toad_script_ctx_t *c, toad_value_t cb, ts_task_completion_fn done,
                          void *done_arg, int64_t *id) {
  return !c || !done || !id ? SALTS_EINVAL
                            : (spawn_task(c, cb, done, done_arg, 1, 0, id) ? SALTS_EINVAL : SALTS_OK);
}

int ts_task_cancel_managed(toad_script_ctx_t *c, int64_t id) {
  if (!c || !c->task_scheduler) return SALTS_EINVAL;
  return request_cancel_by_id(c->task_scheduler, id);
}

size_t ts_task_memory_used(toad_script_ctx_t *c) {
  size_t total = 0;
  ts_task_scheduler_t *s;
  if (!c || !c->task_scheduler) return 0;
  s = c->task_scheduler;
  sync_mutex_lock(&s->mutex);
  for (size_t i = 0; i < s->capacity; ++i) {
    size_t used = task_job_bytes(&s->jobs[i]);
    if (used == SIZE_MAX || used > SIZE_MAX - total) {
      total = SIZE_MAX;
      break;
    }
    total += used;
  }
  sync_mutex_unlock(&s->mutex);
  return total;
}

size_t ts_task_memory_max_used(toad_script_ctx_t *c) {
  size_t max_used = 0;
  ts_task_scheduler_t *s;
  if (!c || !c->task_scheduler) return 0;
  s = c->task_scheduler;
  sync_mutex_lock(&s->mutex);
  for (size_t i = 0; i < s->capacity; ++i) {
    size_t used = task_job_bytes(&s->jobs[i]);
    if (used > max_used) max_used = used;
  }
  sync_mutex_unlock(&s->mutex);
  return max_used;
}

int toad_script_set_task_capacity(toad_script_ctx_t *c, size_t cap) {
  ts_task_scheduler_t *s;
  ts_task_job_t *new_jobs;
  ts_task_job_t *old_jobs;
  size_t old_capacity;

  if (!c || !c->task_scheduler || !cap || cap > TS_TASK_MAX_CAPACITY) {
    if (c) ctx_error(c, TOAD_SCRIPT_ERROR_ARGUMENT, "task capacity must be between 1 and 65536");
    return -1;
  }
  if (ts_executor_ensure_capacity(c, cap) != 0) {
    ctx_error(c, TOAD_SCRIPT_ERROR_STATE, "cannot resize executor queue while work is active");
    return -1;
  }
  new_jobs = (ts_task_job_t *)calloc(cap, sizeof(*new_jobs));
  if (!new_jobs) {
    ctx_error(c, TOAD_SCRIPT_ERROR_OOM, "out of memory resizing task registry");
    return -1;
  }
  s = c->task_scheduler;
  for (size_t i = 0; i < cap; ++i) {
    new_jobs[i].magic = TS_TASK_MAGIC;
    new_jobs[i].scheduler = s;
  }

  sync_mutex_lock(&s->mutex);
  if (s->closing || s->active_count != 0) {
    sync_mutex_unlock(&s->mutex);
    free(new_jobs);
    ctx_error(c, TOAD_SCRIPT_ERROR_STATE, "cannot resize task registry while tasks are active");
    return -1;
  }
  for (size_t i = 0; i < s->capacity; ++i) {
    if (s->jobs[i].in_flight || s->jobs[i].readers != 0 || s->jobs[i].id < 0 ||
        s->jobs[i].state == TS_TASK_RELEASING) {
      sync_mutex_unlock(&s->mutex);
      free(new_jobs);
      ctx_error(c, TOAD_SCRIPT_ERROR_STATE, "cannot resize task registry while tasks are active");
      return -1;
    }
  }
  old_jobs = s->jobs;
  old_capacity = s->capacity;
  s->jobs = new_jobs;
  s->capacity = cap;
  sync_mutex_unlock(&s->mutex);

  for (size_t i = 0; i < old_capacity; ++i) reset_job_payloads(&old_jobs[i]);
  free(old_jobs);
  return 0;
}

size_t ts_task_scheduler_capacity(toad_script_ctx_t *c) {
  return c && c->task_scheduler ? c->task_scheduler->capacity : 0;
}

size_t toad_script_task_active_count(toad_script_ctx_t *c) {
  ts_task_scheduler_t *s;
  size_t n;
  if (!c || !c->task_scheduler) return 0;
  s = c->task_scheduler;
  sync_mutex_lock(&s->mutex);
  n = s->active_count;
  sync_mutex_unlock(&s->mutex);
  return n;
}

size_t toad_script_task_failed_count(toad_script_ctx_t *c) {
  size_t n = 0;
  ts_task_scheduler_t *s;
  if (!c || !c->task_scheduler) return 0;
  s = c->task_scheduler;
  sync_mutex_lock(&s->mutex);
  for (size_t i = 0; i < s->capacity; ++i) n += s->jobs[i].state == TS_TASK_FAILED;
  sync_mutex_unlock(&s->mutex);
  return n;
}
