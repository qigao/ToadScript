#include <toad/detail/grammar_gen.h>
#include <toad/detail/evaluation.h>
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
  TS_TASK_DEFERRED,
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

typedef enum {
  TS_PROMISE_RESOLVE,
  TS_PROMISE_REJECT,
  TS_PROMISE_PENDING,
  TS_PROMISE_ADOPT,
  TS_PROMISE_ERROR,
  TS_PROMISE_GENERATOR,
  TS_PROMISE_ALL,
  TS_PROMISE_SETTLED,
  TS_PROMISE_RACE,
  TS_PROMISE_ANY,
  TS_PROMISE_THEN,
  TS_PROMISE_CATCH,
  TS_PROMISE_FINALLY
} ts_promise_kind_t;

typedef struct {
  ts_promise_kind_t kind;
  toad_value_t input;
  toad_env_t *caller;
} ts_promise_spec_t;

/* Each distinct handle has one owner until the aggregate consumes it. The
 * scheduler mutex protects subscriptions, pending, winner and the wakeup.
 * Input and result values are touched only while the environment is locked. */
typedef struct ts_promise_group_s {
  ts_promise_kind_t kind;
  size_t bytes;
  size_t count;
  size_t pending;
  size_t winner;
  int waiting;
  int inline_alloc;
  coro_executor_await_t wakeup;
  toad_value_t input;
  toad_node_t *site; /* Constructor result or per-branch callback types, owned by env. */
  struct ts_task_job_s *owner;
  struct ts_task_job_s *inline_source;
  struct ts_task_job_s **sources;
} ts_promise_group_t;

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
  int deferred_wait;
  int deferred_ready;
  int64_t executor_for; /* Ticket of the constructor owning this async body. */
  ts_promise_group_t *promise;
  ts_promise_group_t *subscriber;
  /* Non-owning links, protected by the scheduler mutex. A queued resume
   * waits for its predecessor. Only the head may await a nested task. */
  struct ts_task_job_s *previous_resume, *next_resume;
  struct ts_task_job_s *waiting_on, *scan_next;
  struct ts_task_job_s *ready_next;
  size_t subscription_index;
  int env_initialized;
  size_t readers;
  coro_executor_await_t await_handle;
  ts_task_join_waiter_t *join_waiters;
  toad_value_t callback;
  toad_value_t result;
  toad_env_t env;
  ts_promise_group_t inline_promise;
  ts_task_completion_fn completion;
  void *completion_arg;
  char error[TS_TASK_ERROR_SIZE];
} ts_task_job_t;

struct ts_task_scheduler_s {
  toad_script_ctx_t *ctx;
  sync_mutex_t mutex;
  sync_cond_t changed;
  ts_task_job_t *jobs;
  ts_task_job_t *ready_head;
  ts_task_job_t *ready_tail;
  size_t capacity;
  size_t active_count;
  size_t cond_waiters;
  int64_t next_id;
  int closing;
  atomic_int has_ready;
};

static SALTS_THREAD_LOCAL ts_task_job_t *ts_task_current_job;
static const char async_handle_type[] = TOAD_ASYNC_HANDLE_TYPE;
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
         value.data.enum_val.type_name_len == sizeof(async_handle_type) - 1 &&
         value.data.enum_val.type_name &&
         memcmp(value.data.enum_val.type_name, async_handle_type,
                sizeof(async_handle_type) - 1) == 0;
}

static int terminal(ts_task_state_t s) {
  return s == TS_TASK_COMPLETED || s == TS_TASK_FAILED || s == TS_TASK_CANCELLED;
}

static const char *state_name(ts_task_state_t s) {
  static const char *const names[] = {
      "invalid",  "reserved",  "scheduled", "running",   "waiting", "waiting",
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

const void *toad_script_current_task_token(void) {
  return (const void *)ts_task_current_job;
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
    toad_value_destroy(&j->env.error_value);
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

/* An unsettled constructor has no executor coroutine to wake. Cancelling
 * it transfers the right to complete that slot to the cancelling thread. */
static void finish_inline(ts_task_job_t *j, int cancelled);
static void publish_settlement(ts_task_job_t *j, int wait);

typedef struct {
  int wake;
  coro_executor_await_t handle;
  ts_task_job_t *deferred;
} ts_task_cancel_t;

static void push_ready_locked(ts_task_scheduler_t *s, ts_task_job_t *j) {
  j->deferred_ready = 1;
  j->ready_next = NULL;
  if (s->ready_tail) s->ready_tail->ready_next = j;
  else s->ready_head = j;
  s->ready_tail = j;
  atomic_store_explicit(&s->has_ready, 1, memory_order_release);
}

static ts_task_job_t *pop_ready_locked(ts_task_scheduler_t *s) {
  ts_task_job_t *j = s->ready_head;
  if (!j) return NULL;
  s->ready_head = j->ready_next;
  if (!s->ready_head) {
    s->ready_tail = NULL;
    atomic_store_explicit(&s->has_ready, 0, memory_order_release);
  }
  j->ready_next = NULL;
  j->deferred_ready = 0;
  return j;
}

static void unlink_ready_locked(ts_task_scheduler_t *s, ts_task_job_t *target) {
  ts_task_job_t *prev = NULL;
  ts_task_job_t *cur = s->ready_head;
  while (cur) {
    if (cur == target) {
      if (prev) prev->ready_next = cur->ready_next;
      else s->ready_head = cur->ready_next;
      if (s->ready_tail == cur) s->ready_tail = prev;
      cur->ready_next = NULL;
      cur->deferred_ready = 0;
      if (!s->ready_head) atomic_store_explicit(&s->has_ready, 0, memory_order_release);
      return;
    }
    prev = cur;
    cur = cur->ready_next;
  }
}

static int promise_is_combinator(ts_promise_kind_t kind) {
  return kind == TS_PROMISE_THEN || kind == TS_PROMISE_CATCH || kind == TS_PROMISE_FINALLY ||
         kind == TS_PROMISE_ALL || kind == TS_PROMISE_SETTLED || kind == TS_PROMISE_RACE ||
         kind == TS_PROMISE_ANY;
}

static int request_cancel_locked(ts_task_job_t *j, ts_task_cancel_t *signal) {
  if (!j || j->state == TS_TASK_EMPTY || j->state == TS_TASK_RELEASING || terminal(j->state) ||
      j->cancelled) return SALTS_EALREADY;
  j->cancelled = 1;
  if (j->deferred_ready) {
    unlink_ready_locked(j->scheduler, j);
    signal->deferred = j;
  } else if (j->state == TS_TASK_DEFERRED) {
    j->deferred_wait = 0;
    signal->deferred = j;
  }
  if (j->state != TS_TASK_RESERVED) j->state = TS_TASK_CANCELLING;
  if (j->await_active) {
    signal->handle = j->await_handle;
    signal->wake = 1;
  }
  return SALTS_OK;
}

static void deliver_cancel(ts_task_scheduler_t *s, const ts_task_cancel_t *signal) {
  if (signal->deferred) finish_inline(signal->deferred, 1);
  if (signal->wake)
    (void)coro_executor_await_complete(s->ctx->executor, signal->handle, SALTS_ECANCELED);
}

static int request_cancel_by_id(ts_task_scheduler_t *s, int64_t id) {
  ts_task_cancel_t signal = {0};
  if (!s) return SALTS_EINVAL;
  sync_mutex_lock(&s->mutex);
  int rc = request_cancel_locked(find_locked(s, id), &signal);
  sync_mutex_unlock(&s->mutex);
  deliver_cancel(s, &signal);
  return rc;
}

static toad_value_t async_throw(toad_env_t *env, const char *message);

static toad_value_t promise_item(const ts_promise_group_t *g, size_t i) {
  if (g->input.type == TOAD_VAL_VECTOR) return toad_val_num(g->input.data.vector.data[i]);
  if (g->input.type == TOAD_VAL_TYPED_ARRAY) return toad_typed_array_get_value(g->input, i);
  return toad_list_get(&g->input, i);
}

static void promise_observe_locked(ts_promise_group_t *g, size_t index, int success) {
  if (g->winner == SIZE_MAX &&
      (g->kind == TS_PROMISE_RACE || (g->kind == TS_PROMISE_ANY && success) ||
       (g->kind == TS_PROMISE_ALL && !success)))
    g->winner = index;
}

static int promise_ready_locked(const ts_promise_group_t *g) {
  return !g->pending || g->winner != SIZE_MAX;
}

/* Follow mandatory waits before adding an edge. The temporary queue lives
 * in the fixed registry, visits each job at most once and never recurses.
 * Race/any can settle from an independent winner, unlike allSettled. */
static void enqueue_wait_locked(ts_task_job_t **tail, ts_task_job_t *job) {
  if (!job || !job->in_flight || job->scan_next) return;
  (*tail)->scan_next = job;
  job->scan_next = job;
  *tail = job;
}

static int waits_for_locked(ts_task_job_t *start, ts_task_job_t *wanted) {
  if (!start || !wanted || !start->in_flight) return 0;
  ts_task_job_t *tail = start;
  start->scan_next = start;
  int found = 0;
  for (ts_task_job_t *j = start;; j = j->scan_next) {
    if (j == wanted) {
      found = 1;
      break;
    }
    enqueue_wait_locked(&tail, j->previous_resume);
    enqueue_wait_locked(&tail, j->waiting_on);
    ts_promise_group_t *g = j->promise;
    if (g && !promise_ready_locked(g) &&
        (g->pending == 1 || (g->kind != TS_PROMISE_RACE && g->kind != TS_PROMISE_ANY))) {
      for (size_t i = 0; i < g->count; ++i) enqueue_wait_locked(&tail, g->sources[i]);
    }
    if (j == tail) break;
  }
  while (start) {
    ts_task_job_t *next = start == tail ? NULL : start->scan_next;
    start->scan_next = NULL;
    start = next;
  }
  return found;
}

/* Each request occupies exactly one existing task slot. Keep the generator
 * itself on the engine side. Its retained input is the identity of the FIFO. */
static int queue_resume_locked(ts_task_job_t *j) {
  ts_task_scheduler_t *s = j->scheduler;
  toad_coroutine_t *generator = promise_item(j->promise, 0).data.coroutine.coro;
  for (size_t i = 0; i < s->capacity; ++i) {
    ts_task_job_t *tail = &s->jobs[i];
    if (tail == j || tail->next_resume || !tail->promise ||
        tail->promise->kind != TS_PROMISE_GENERATOR ||
        promise_item(tail->promise, 0).data.coroutine.coro != generator) continue;
    if (waits_for_locked(tail, current_job(s->ctx))) return -1;
    tail->next_resume = j;
    j->previous_resume = tail;
    j->promise->pending = 1;
    break;
  }
  return 0;
}

/* Admission failure restores every claim. Once submitted, a short-circuiting
 * group transfers unfinished inputs to the executor for automatic disposal. */
static void release_promise(ts_task_job_t *j, int consume) {
  ts_task_scheduler_t *s = j->scheduler;
  coro_executor_await_t wakeup = {0};
  int wake = 0;
  sync_mutex_lock(&s->mutex);
  ts_promise_group_t *g = j->promise;
  j->promise = NULL;
  if (j->previous_resume) j->previous_resume->next_resume = j->next_resume;
  if (j->next_resume) {
    j->next_resume->previous_resume = j->previous_resume;
    if (!j->previous_resume) {
      ts_promise_group_t *next = j->next_resume->promise;
      next->pending = 0;
      if (next->waiting) {
        next->waiting = 0;
        wakeup = next->wakeup;
        wake = 1;
      }
    }
  }
  j->previous_resume = j->next_resume = NULL;
  for (size_t i = 0; i < g->count; ++i) {
    ts_task_job_t *source = g->sources[i];
    if (!source || source->subscriber != g || source->subscription_index != i) continue;
    source->subscriber = NULL;
    if (!consume) {
      source->async_claimed = 0;
    } else if (source->in_flight) {
      source->auto_release = 1;
    } else {
      source->state = TS_TASK_RELEASING;
      sync_mutex_unlock(&s->mutex);
      reset_job_payloads(source);
      sync_mutex_lock(&s->mutex);
      clear_job_header_locked(source);
    }
  }
  sync_mutex_unlock(&s->mutex);
  if (wake) (void)coro_executor_await_complete(s->ctx->executor, wakeup, SALTS_OK);
  toad_value_destroy(&g->input);
  if (!g->inline_alloc) free(g);
}

/* A resolver outlives the call frame and may outlive its task. Only the
 * immutable ticket crosses that boundary. Environment serialization keeps
 * the job alive while copying the value. The scheduler mutex commits the
 * subscription or the wakeup atomically with the first settlement. */
static void settle_promise(toad_script_ctx_t *ctx, int64_t id, int reject, toad_value_t value) {
  ts_task_scheduler_t *s = ctx->task_scheduler;
  sync_mutex_lock(&s->mutex);
  ts_task_job_t *j = find_locked(s, id);
  ts_promise_group_t *g = j ? j->promise : NULL;
  if (!g || g->kind != TS_PROMISE_PENDING || j->cancelled) {
    sync_mutex_unlock(&s->mutex);
    return;
  }
  int deferred = j->state == TS_TASK_DEFERRED;
  if (deferred) j->state = TS_TASK_RUNNING;
  const char *error = NULL;
  if (!reject && ts_async_is_handle(value)) {
    ts_task_job_t *source = find_locked(s, value.data.enum_val.value);
    if (source == j || waits_for_locked(source, j))
      error = "Promise: cyclic resolution";
    else if (!source || source->async_claimed || source == current_job(ctx))
      error = "Promise: invalid, consumed, or already awaited AsyncHandle";
    else {
      g->kind = TS_PROMISE_ADOPT;
      g->sources[0] = source;
      source->async_claimed = 1;
      source->subscriber = g;
      source->subscription_index = 0;
      g->pending = source->in_flight != 0;
    }
  } else {
    /* No other script can settle this job while we hold the environment
       lock. Do not hold the registry lock across an allocator or GC walk. */
    sync_mutex_unlock(&s->mutex);
    size_t bytes = toad_value_retained_bytes(&value);
    size_t limit = ctx->memory_policy.max_task_bytes;
    size_t types = g->site ? mem_pool_total_used(&j->env.arena) : 0;
    if (bytes == SIZE_MAX || g->bytes > limit || types > limit - g->bytes ||
        bytes > limit - g->bytes - types)
      error = "Promise: settlement exceeds task memory quota";
    else if (toad_value_copy_to_env(value, &j->env, &g->input) != 0)
      error = "Promise: cannot copy settlement";
    sync_mutex_lock(&s->mutex);
    if (!error) {
      g->bytes += bytes;
      g->kind = reject ? TS_PROMISE_REJECT : TS_PROMISE_RESOLVE;
      g->pending = 0;
    }
  }
  if (error) {
    copy_error(j->error, sizeof(j->error), error);
    g->kind = TS_PROMISE_ERROR;
    g->pending = 0;
  }
  int wait = g->pending != 0;
  if (deferred && wait && !j->cancelled) j->state = TS_TASK_SCHEDULED;
  sync_mutex_unlock(&s->mutex);
  if (deferred) publish_settlement(j, wait);
}

static toad_value_t fn_promise_settle(size_t n, toad_value_t *a, toad_env_t *env, void *data) {
  if (n != 3 || a[0].type != TOAD_VAL_INTEGER || a[0].data.integer >= 0 ||
      a[1].type != TOAD_VAL_INTEGER)
    return async_throw(env, "Promise: invalid resolver");
  settle_promise(data, a[0].data.integer, a[1].data.integer != 0, a[2]);
  return (toad_value_t){.type = TOAD_VAL_NULL};
}

static int call_promise_executor(ts_task_job_t *j, const ts_promise_spec_t *spec) {
  toad_env_t *env = spec->caller;
  toad_value_t cb = spec->input;
  int method = cb.type == TOAD_VAL_BOUND_METHOD;
  const toad_func_t *bound = method ? cb.data.bound_method_val.method : NULL;
  const toad_node_t *body = method ? bound->data.script.body : cb.data.function.body;
  if (!body || (body->type == TOAD_NODE_BLOCK && body->data.block.is_generator)) {
    async_throw(env, "Promise executor must have a non-generator body");
    return -1;
  }
  int asynchronous = toad_async_wrapper(body);
  size_t count = method ? bound->data.script.arg_count : toad_func_arg_count(cb);
  toad_node_t **params = method ? bound->data.script.arg_params : cb.data.function.arg_params;
  if (count > 2 || (count && params[count - 1]->type == TOAD_NODE_SPREAD)) count = 2;
  toad_value_t resolvers[2] = {0};
  for (size_t i = 0; i < count; ++i) {
    toad_value_t fn = toad_promise_settler(env, j->id, i != 0);
    if (env->aborted || env->flow != toad_FLOW_NORMAL || fn.type != TOAD_VAL_FUNCTION) {
      toad_values_destroy(resolvers, i);
      if (!env->aborted && env->flow == toad_FLOW_NORMAL)
        async_throw(env, "Promise: cannot create resolver");
      return -1;
    }
    resolvers[i] = toad_value_retain(fn);
  }
  toad_value_t ignored = method ? toad_oop_call_bound_method(cb, count, resolvers, env)
                                : toad_call_function_value(cb, count, resolvers, env);
  if (asynchronous && !env->aborted && env->flow == toad_FLOW_NORMAL) {
    /* The lowered async wrapper creates a private task. No script receives
       its handle. Claim it before dropping the caller's environment lock. */
    ts_task_scheduler_t *s = j->scheduler;
    sync_mutex_lock(&s->mutex);
    ts_task_job_t *producer = ts_async_is_handle(ignored)
                                  ? find_locked(s, ignored.data.enum_val.value) : NULL;
    int owned = producer && producer->in_flight && !producer->async_claimed;
    if (owned) {
      producer->executor_for = j->id;
      producer->async_claimed = 1;
      producer->auto_release = 1;
    }
    sync_mutex_unlock(&s->mutex);
    if (!owned) async_throw(env, "Promise: cannot claim async executor");
  }
  toad_value_destroy(&ignored);
  toad_values_destroy(resolvers, count);
  /* A script exception is a rejection. Host interruption and allocation
     failures still abort the enclosing operation and release the slot. */
  if (env->aborted) return -1;
  if (env->flow == toad_FLOW_THROW) {
    settle_promise(j->scheduler->ctx, j->id, 1, env->error_value);
    toad_value_destroy(&env->error_value);
    env->flow = toad_FLOW_NORMAL;
    env->error_msg[0] = '\0';
    env->error_line = env->error_column = 0;
  }
  return env->flow == toad_FLOW_NORMAL ? 0 : -1;
}

static int prepare_promise(ts_task_job_t *j, const ts_promise_spec_t *spec) {
  ts_task_scheduler_t *s = j->scheduler;
  size_t count = 0, limit = s->ctx->memory_policy.max_task_bytes;
  toad_value_t input = spec->input;
  if (spec->kind == TS_PROMISE_PENDING) {
    count = 1; /* Reserve space to adopt one task without a second admission. */
    input = (toad_value_t){.type = TOAD_VAL_NULL};
  } else if (spec->kind == TS_PROMISE_THEN || spec->kind == TS_PROMISE_CATCH ||
      spec->kind == TS_PROMISE_FINALLY) {
    count = 1; /* Only the receiver is a dependency. The rest are callbacks. */
  } else if (spec->kind != TS_PROMISE_RESOLVE && spec->kind != TS_PROMISE_REJECT &&
             spec->kind != TS_PROMISE_GENERATOR) {
    if (input.type == TOAD_VAL_VECTOR) count = input.data.vector.size;
    else if (input.type == TOAD_VAL_TYPED_ARRAY) count = input.data.typed_array.count;
    else if (input.type == TOAD_VAL_LIST || input.type == TOAD_VAL_SET)
      count = input.data.list.count;
    else {
      async_throw(spec->caller, "Promise: expected an array or set");
      return -1;
    }
    if (!count && spec->kind == TS_PROMISE_RACE) {
      async_throw(spec->caller, "Promise.race: empty input would never settle");
      return -1;
    }
  }
  size_t retained = toad_value_retained_bytes(&input);
  if (limit < sizeof(ts_promise_group_t) ||
      count > (limit - sizeof(ts_promise_group_t)) / sizeof(ts_task_job_t *) ||
      retained == SIZE_MAX ||
      retained > limit - sizeof(ts_promise_group_t) - count * sizeof(ts_task_job_t *)) {
    async_throw(spec->caller, "Promise: input exceeds task memory quota");
    return -1;
  }
  size_t bytes = sizeof(ts_promise_group_t) + count * sizeof(ts_task_job_t *);
  ts_promise_group_t *g;
  if (count <= 1) {
    g = &j->inline_promise;
    memset(g, 0, sizeof(*g));
    g->inline_alloc = 1;
    g->sources = &g->inline_source;
  } else {
    g = calloc(1, bytes);
    if (!g) {
      async_throw(spec->caller, "Promise: cannot allocate aggregate");
      return -1;
    }
    g->sources = (ts_task_job_t **)(g + 1);
  }
  j->promise = g;
  g->owner = j;
  g->kind = spec->kind;
  g->bytes = bytes + retained;
  g->count = count;
  g->winner = SIZE_MAX;
  if (g->kind == TS_PROMISE_PENDING || g->kind == TS_PROMISE_THEN ||
      g->kind == TS_PROMISE_CATCH || g->kind == TS_PROMISE_FINALLY) {
    if (!toad_capture_promise_site(spec->caller, &j->env, &g->site)) {
      async_throw(spec->caller, "Promise: cannot bind result types");
      return -1;
    }
    /* The task arena is counted by task_job_bytes. Do not charge it a
     * second time to g->bytes when admitting the source or the result. */
    if (g->site && mem_pool_total_used(&j->env.arena) > limit - g->bytes) {
      async_throw(spec->caller, g->kind == TS_PROMISE_PENDING
          ? "Promise: result type exceeds task memory quota"
          : "Promise: callback types exceed task memory quota");
      return -1;
    }
  }
  if (g->kind == TS_PROMISE_PENDING) {
    g->input = input;
    g->pending = 1;
    return call_promise_executor(j, spec);
  }
  g->input = toad_value_clone_to_env(input, &j->env);
  if (j->env.aborted || g->input.type != input.type) {
    async_throw(spec->caller, "Promise: cannot copy input");
    return -1;
  }

  sync_mutex_lock(&s->mutex);
  if (spec->kind == TS_PROMISE_GENERATOR && queue_resume_locked(j)) {
    sync_mutex_unlock(&s->mutex);
    async_throw(spec->caller, "Async generator resume would wait on itself");
    return -1;
  }
  for (size_t i = 0; i < count; ++i) {
    toad_value_t item = promise_item(g, i);
    if (!ts_async_is_handle(item)) {
      promise_observe_locked(g, i, 1);
      continue;
    }
    ts_task_job_t *source = find_locked(s, item.data.enum_val.value);
    if (!source || source == j || source == current_job(s->ctx) ||
        (source->async_claimed && source->subscriber != g)) {
      sync_mutex_unlock(&s->mutex);
      async_throw(spec->caller, "Promise: invalid, consumed, or already awaited AsyncHandle");
      return -1;
    }
    g->sources[i] = source;
    if (source->subscriber == g) continue;
    source->subscriber = g;
    source->subscription_index = i;
    source->async_claimed = 1;
    if (source->in_flight) ++g->pending;
    else promise_observe_locked(g, i, source->state == TS_TASK_COMPLETED);
  }
  sync_mutex_unlock(&s->mutex);
  return 0;
}

static int wait_promise(ts_task_job_t *j) {
  ts_promise_group_t *g = j->promise;
  ts_task_scheduler_t *s = j->scheduler;
  int status = SALTS_OK;
  sync_mutex_lock(&s->mutex);
  if (promise_ready_locked(g)) {
    sync_mutex_unlock(&s->mutex);
    return SALTS_OK;
  }
  int rc = coro_executor_await_begin(&g->wakeup);
  if (rc == SALTS_OK) g->waiting = 1;
  sync_mutex_unlock(&s->mutex);
  if (rc != SALTS_OK) return rc;
  rc = ts_task_wait_await(s->ctx, g->wakeup, &status);
  sync_mutex_lock(&s->mutex);
  g->waiting = 0;
  sync_mutex_unlock(&s->mutex);
  return rc == SALTS_OK ? status : rc;
}

static toad_value_t promise_outcome(ts_task_job_t *j, size_t index, int *success) {
  ts_task_job_t *source = j->promise->sources[index];
  *success = !source || source->state == TS_TASK_COMPLETED;
  if (!source) return toad_value_borrow(promise_item(j->promise, index));
  toad_value_t value;
  if (*success) value = source->result;
  else if (source->state == TS_TASK_FAILED && source->env.flow == toad_FLOW_THROW &&
           !source->env.aborted)
    value = source->env.error_value;
  else value = toad_val_str(vstr_from_cstr(source->error));
  return toad_value_clone_to_env(value, &j->env);
}

static toad_value_t promise_reject(toad_env_t *env, toad_value_t reason) {
  toad_value_destroy(&env->error_value);
  env->error_value = reason;
  env->flow = toad_FLOW_THROW;
  return (toad_value_t){.type = TOAD_VAL_NULL};
}

static toad_value_t run_continuation(ts_task_job_t *j) {
  ts_promise_group_t *g = j->promise;
  int success;
  toad_value_t outcome = promise_outcome(j, 0, &success);
  if (g->kind == TS_PROMISE_CATCH && success) return outcome;
  size_t slot = g->kind == TS_PROMISE_THEN && !success ? 2 : 1;
  toad_node_t *site = g->site;
  const toad_type_t *contract = site ? site->type_args : NULL;
  if (contract && slot == 2) contract = contract->next;
  toad_value_t cb = toad_list_get(&g->input, slot);
  if (cb.type == TOAD_VAL_FUNCTION || cb.type == TOAD_VAL_BOUND_METHOD) {
    size_t arity = cb.type == TOAD_VAL_FUNCTION
                       ? toad_func_arg_count(cb)
                       : cb.data.bound_method_val.method->data.script.arg_count;
    size_t argc = arity && g->kind != TS_PROMISE_FINALLY ? 1 : 0;
    toad_value_t arg = toad_value_borrow(outcome);
    /* A continuation is consumed once. Its private site now describes
     * the selected callback, independent of the unselected branch. */
    if (site) site->type_args = contract ? contract->children : NULL;
    toad_value_t result;
    if (!eval_callable_value(cb, NULL, argc, &arg, &j->env, site, &result)) {
      toad_value_destroy(&outcome);
      return async_throw(&j->env, "Promise: invalid callback");
    }
    if (!j->env.aborted && j->env.flow == toad_FLOW_NORMAL && ts_async_is_handle(result)) {
      toad_value_t inner = result;
      result = ts_async_await(j->scheduler->ctx, &j->env, inner);
      toad_value_destroy(&inner);
    }
    if (j->env.aborted || j->env.flow != toad_FLOW_NORMAL) {
      toad_value_destroy(&outcome);
      return result;
    }
    if (g->kind == TS_PROMISE_FINALLY) {
      toad_value_destroy(&result);
    } else {
      toad_value_destroy(&outcome);
      outcome = result;
      success = 1;
    }
  }
  if (!success) return promise_reject(&j->env, outcome);
  /* A missing or null fulfillment handler forwards the original value.
   * Its explicit result contract still applies to dynamic inputs. */
  if (contract && contract->result) {
    const toad_type_t *type = contract->result;
    if ((type->name && !strcmp(type->name, "void")) ||
        !toad_check_value(type, outcome, &j->env, site, "Promise callback result")) {
      toad_value_destroy(&outcome);
      return (toad_value_t){.type = TOAD_VAL_NULL};
    }
  }
  return outcome;
}

static toad_value_t run_promise(ts_task_job_t *j) {
  ts_promise_group_t *g = j->promise;
  if (g->kind != TS_PROMISE_RESOLVE && g->kind != TS_PROMISE_REJECT &&
      wait_promise(j) != SALTS_OK)
    return async_throw(&j->env, "Promise: wait interrupted");
  if (g->kind == TS_PROMISE_ERROR) return async_throw(&j->env, j->error);
  if (g->kind == TS_PROMISE_RESOLVE || g->kind == TS_PROMISE_REJECT ||
      g->kind == TS_PROMISE_ADOPT) {
    int success = g->kind != TS_PROMISE_REJECT;
    toad_value_t input = g->input;
    g->input = (toad_value_t){.type = TOAD_VAL_NULL};
    if (g->kind == TS_PROMISE_ADOPT) input = promise_outcome(j, 0, &success);
    if (!success) return promise_reject(&j->env, input);
    if (g->site && !j->env.aborted &&
        !toad_check_value(g->site->type_args, input, &j->env, g->site, "Promise value")) {
      toad_value_destroy(&input);
      return (toad_value_t){.type = TOAD_VAL_NULL};
    }
    return input;
  }
  if (g->kind == TS_PROMISE_GENERATOR)
    return toad_generator_result(promise_item(g, 0).data.coroutine.coro,
                                 (toad_generator_action_t)promise_item(g, 1).data.integer,
                                 promise_item(g, 2), &j->env);
  if (g->kind == TS_PROMISE_THEN || g->kind == TS_PROMISE_CATCH ||
      g->kind == TS_PROMISE_FINALLY)
    return run_continuation(j);
  if (g->winner != SIZE_MAX) {
    int success;
    toad_value_t outcome = promise_outcome(j, g->winner, &success);
    if (!g->sources[g->winner]) outcome = toad_value_clone_to_env(outcome, &j->env);
    return success ? outcome : promise_reject(&j->env, outcome);
  }

  toad_value_t results = toad_val_list_empty();
  size_t budget = j->scheduler->ctx->memory_policy.max_task_bytes;
  for (size_t i = 0; i < g->count; ++i) {
    int success;
    toad_value_t outcome = promise_outcome(j, i, &success);
    if (g->kind == TS_PROMISE_SETTLED) {
      toad_value_t entry = toad_val_object();
      int rc = toad_map_set(&entry, "status",
                         toad_val_str(vstr_from_cstr(success ? "fulfilled" : "rejected"))) ||
               toad_map_set(&entry, success ? "value" : "reason", outcome);
      toad_value_destroy(&outcome);
      outcome = entry;
      if (rc) {
        toad_value_destroy(&outcome);
        goto failed;
      }
    }
    size_t retained = toad_value_retained_bytes(&outcome);
    if (j->env.aborted || budget < sizeof(outcome) || retained > budget - sizeof(outcome) ||
        toad_list_push(&results, outcome) != 0) {
      toad_value_destroy(&outcome);
      goto failed;
    }
    budget -= sizeof(outcome) + retained;
    toad_value_destroy(&outcome);
  }
  if (g->kind != TS_PROMISE_ANY) return results;

  toad_value_t aggregate = toad_val_object();
  if (toad_map_set(&aggregate, "name", toad_val_str(vstr_from_cstr("AggregateError"))) ||
      toad_map_set(&aggregate, "errors", results)) {
    toad_value_destroy(&aggregate);
    goto failed;
  }
  toad_value_destroy(&results);
  return promise_reject(&j->env, aggregate);
failed:
  toad_value_destroy(&results);
  return async_throw(&j->env, "Promise: cannot store results within task memory quota");
}

static size_t task_job_bytes(const ts_task_job_t *j) {
  size_t env_bytes;
  size_t res_bytes;
  if (!j || !j->env_initialized || j->state == TS_TASK_RELEASING || j->state == TS_TASK_RESERVED)
    return 0;
  env_bytes = toad_env_retained_bytes(&j->env);
  res_bytes = toad_value_retained_bytes(&j->result);
  if (env_bytes == SIZE_MAX || res_bytes > SIZE_MAX - env_bytes) return SIZE_MAX;
  size_t total = env_bytes + res_bytes;
  if (j->promise) {
    if (j->promise->bytes > SIZE_MAX - total) return SIZE_MAX;
    total += j->promise->bytes;
  }
  return total;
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

  ts_env_lock(c);
  if (j->executor_for && (cancelled || failed)) {
    toad_value_t reason = !cancelled && !j->env.aborted && j->env.flow == toad_FLOW_THROW
                              ? j->env.error_value : toad_val_str(vstr_from_cstr(j->error));
    settle_promise(c, j->executor_for, 1, reason);
  }
  if (j->promise) release_promise(j, 1);
  release_callback(j);
  ts_env_unlock(c);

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

static void check_task_quota(ts_task_job_t *j) {
  size_t used = task_job_bytes(j);
  if (used == SIZE_MAX || used > j->scheduler->ctx->memory_policy.max_task_bytes) {
    j->native_failed = 1;
    j->env.aborted = 1;
    copy_error(j->error, sizeof(j->error), "task result exceeded the configured memory quota");
  }
}

static void run_task(coro_t *co, void *arg) {
  ts_task_job_t *j = (ts_task_job_t *)arg;
  toad_script_ctx_t *c;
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
  if (j->promise) {
    j->result = run_promise(j);
    release_promise(j, 1);
  } else {
    j->result = toad_call_function_value(j->callback, 0, NULL, &j->env);
  }
  check_task_quota(j);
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

static int enqueue_task(ts_task_job_t *j);

static void task_finalize(void *arg) {
  ts_task_job_t *j = (ts_task_job_t *)arg;
  if (!j || !j->scheduler) return;
  ts_task_scheduler_t *s = j->scheduler;
  int on_executor = s->ctx->executor && coro_executor_current() == s->ctx->executor;
  coro_executor_await_t wakeup = {0};
  ts_task_job_t *enqueue_owner = NULL;
  int wake = 0;

  sync_mutex_lock(&s->mutex);
  if (j->auto_release) {
    j->state = TS_TASK_RELEASING;
    sync_mutex_unlock(&s->mutex);
    ts_env_lock(s->ctx);
    reset_job_payloads(j);
    ts_env_unlock(s->ctx);
    sync_mutex_lock(&s->mutex);
    deactivate_locked(s, j);
    clear_job_header_locked(j);
    sync_mutex_unlock(&s->mutex);
    return;
  }

  j->in_flight = 0;
  deactivate_locked(s, j);
  ts_promise_group_t *g = j->subscriber;
  if (g) {
    --g->pending;
    promise_observe_locked(g, j->subscription_index, j->state == TS_TASK_COMPLETED);
    if (promise_ready_locked(g)) {
      if (g->waiting) {
        g->waiting = 0;
        wakeup = g->wakeup;
        wake = 1;
      } else if (g->owner && g->owner->deferred_wait && !g->owner->cancelled && !s->closing &&
                 !atomic_load_explicit(&s->ctx->closing, memory_order_acquire)) {
        g->owner->deferred_wait = 0;
        g->owner->state = TS_TASK_SCHEDULED;
        if (!on_executor) push_ready_locked(s, g->owner);
        else enqueue_owner = g->owner;
      }
    }
  }
  if (j->id < 0 && s->cond_waiters > 0) sync_cond_broadcast(&s->changed);
  sync_mutex_unlock(&s->mutex);
  if (wake) (void)coro_executor_await_complete(s->ctx->executor, wakeup, SALTS_OK);
  if (enqueue_owner && enqueue_task(enqueue_owner) != SALTS_OK) {
    enqueue_owner->native_failed = 1;
    copy_error(enqueue_owner->error, sizeof(enqueue_owner->error),
               "Promise: executor rejected continuation");
    finish_inline(enqueue_owner, 0);
  }
}

static int enqueue_task(ts_task_job_t *j) {
  coro_executor_task_t task = {run_task, cancel_task, task_finalize, j};
  return coro_executor_try_submit_to(j->scheduler->ctx->executor, 0, &task);
}

/* Plain values and settled handles commit before returning to script. In
 * particular race([p, value]) must respect a resolver called just above it. */
static void finish_inline(ts_task_job_t *j, int cancelled) {
  if (!cancelled && !j->native_failed) {
    ts_task_job_t *prev_job = ts_task_current_job;
    ts_task_current_job = j;
    j->env.aborted = 0;
    j->env.flow = toad_FLOW_NORMAL;
    j->env.curr_nodes = 0;
    j->env.curr_loop_iterations = 0;
    j->env.curr_recursion = 0;
    j->env.error_msg[0] = '\0';
    j->result = run_promise(j);
    ts_task_current_job = prev_job;
    release_promise(j, 1);
    check_task_quota(j);
  }
  finish(j, cancelled);
  task_finalize(j);
}

void ts_task_flush_ready(toad_script_ctx_t *c) {
  ts_task_scheduler_t *s = c ? c->task_scheduler : NULL;
  if (!s || !atomic_load_explicit(&s->has_ready, memory_order_acquire)) return;
  for (;;) {
    sync_mutex_lock(&s->mutex);
    if (s->closing || atomic_load_explicit(&c->closing, memory_order_acquire)) {
      sync_mutex_unlock(&s->mutex);
      return;
    }
    ts_task_job_t *j = pop_ready_locked(s);
    sync_mutex_unlock(&s->mutex);
    if (!j) return;
    if (enqueue_task(j) != SALTS_OK) {
      j->native_failed = 1;
      copy_error(j->error, sizeof(j->error), "Promise: executor rejected continuation");
      finish_inline(j, 0);
    }
  }
}

static void publish_settlement(ts_task_job_t *j, int wait) {
  if (wait) {
    /* An adopted task needs an executor only if it is still in flight. */
    if (enqueue_task(j) == SALTS_OK) return;
    j->native_failed = 1;
    copy_error(j->error, sizeof(j->error), "Promise: executor rejected adoption");
  }
  finish_inline(j, 0);
}

static int spawn_task(toad_script_ctx_t *c, toad_value_t cb, ts_task_completion_fn done,
                      void *done_arg, int drop, int64_t id, int64_t *out,
                      const ts_promise_spec_t *promise) {
  ts_task_scheduler_t *s = c ? c->task_scheduler : NULL;
  ts_task_job_t *j = NULL;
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
  if (!promise) attach_closure(c, cb);
  init_env(j, c);
  if (j->env.aborted) {
    fail_task(c, TOAD_SCRIPT_ERROR_OOM, j->env.error_msg);
    rc = SALTS_OK;
    goto rollback;
  }
  if (promise && prepare_promise(j, promise) != 0) {
    rc = SALTS_OK;
    goto rollback;
  }

  int on_executor = c->executor && coro_executor_current() == c->executor;
  sync_mutex_lock(&s->mutex);
  j->env_initialized = 1;
  int combinator = promise && promise_is_combinator(j->promise->kind);
  int deferred_pending = promise && j->promise->kind == TS_PROMISE_PENDING;
  int deferred_wait = combinator && !promise_ready_locked(j->promise);
  int deferred_ready = combinator && !deferred_wait && !on_executor;
  int ready = promise && (promise->kind == TS_PROMISE_RESOLVE ||
                           promise->kind == TS_PROMISE_REJECT ||
                           (promise->kind == TS_PROMISE_PENDING && promise_ready_locked(j->promise)));
  int cancelled = j->cancelled;
  if (!cancelled) {
    if (deferred_pending || deferred_wait) {
      j->state = TS_TASK_DEFERRED;
      j->deferred_wait = deferred_wait;
    } else {
      j->state = TS_TASK_SCHEDULED;
      if (deferred_ready) push_ready_locked(s, j);
    }
  }
  sync_mutex_unlock(&s->mutex);

  if (cancelled || ready || deferred_pending || deferred_wait || deferred_ready) {
    if (cancelled || ready) finish_inline(j, cancelled);
    return 0;
  }

  rc = enqueue_task(j);
  if (rc == SALTS_OK) return 0;

rollback:
  /* No executor callback will run. Restore input handles before freeing the slot. */
  if (j->promise) release_promise(j, 0);
  sync_mutex_lock(&s->mutex);
  j->env_initialized = 1;
  j->state = TS_TASK_RELEASING;
  sync_mutex_unlock(&s->mutex);
  reset_job_payloads(j);
  sync_mutex_lock(&s->mutex);
  deactivate_locked(s, j);
  clear_job_header_locked(j);
  sync_mutex_unlock(&s->mutex);

  if (rc == SALTS_OK) return -1; /* Admission already reported the error. */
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
  return spawn_task(c, a[0], NULL, NULL, 0, 0, &id, NULL) ? toad_val_num(0) : toad_val_int(id);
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
  if (spawn_task(ctx, a[0], NULL, NULL, 0, id, &id, NULL) != 0) {
    /* spawn_task reports into the root or current task environment. The call
     * frame must also carry the failure through ordinary function dispatch. */
    env->aborted = 1;
    copy_error(env->error_msg, sizeof(env->error_msg), ts_task_execution_env(ctx)->error_msg);
    return toad_val_num(0);
  }
  return toad_val_enum(vstr_from_cstr(async_handle_type), (vstr){0}, id, 0);
}

static toad_value_t submit_promise(size_t n, toad_value_t *args, toad_env_t *env,
                                   toad_script_ctx_t *ctx, ts_promise_kind_t kind) {
  int single = kind == TS_PROMISE_RESOLVE || kind == TS_PROMISE_REJECT;
  int chain = kind == TS_PROMISE_THEN || kind == TS_PROMISE_CATCH || kind == TS_PROMISE_FINALLY;
  toad_value_t input;
  if (kind == TS_PROMISE_PENDING) {
    if (n != 1 ||
        !(args[0].type == TOAD_VAL_FUNCTION ||
          (args[0].type == TOAD_VAL_BOUND_METHOD && args[0].data.bound_method_val.method)))
      return async_throw(env, "Promise expects a callable executor");
    input = args[0];
  } else if (chain) {
    if (!n || !ts_async_is_handle(args[0]) || n > (kind == TS_PROMISE_THEN ? 3u : 2u))
      return async_throw(env, "Promise: invalid continuation arguments");
    for (size_t i = 1; i < n; ++i)
      if (args[i].type != TOAD_VAL_FUNCTION && args[i].type != TOAD_VAL_NULL &&
          !(args[i].type == TOAD_VAL_BOUND_METHOD && args[i].data.bound_method_val.method))
        return async_throw(env, "Promise: expected a callback");
    input = toad_val_list_ex(args, n, 0);
  } else {
    if (n > 1 || (!single && !n)) return async_throw(env, "Promise: invalid argument count");
    input = n ? args[0] : (toad_value_t){.type = TOAD_VAL_NULL};
  }
  if (kind == TS_PROMISE_RESOLVE && ts_async_is_handle(input))
    return toad_value_clone_to_env(input, env);

  int64_t id = async_id();
  if (!id) return async_throw(env, "Promise: handle space exhausted");
  ts_promise_spec_t spec = {kind, input, env};
  if (spawn_task(ctx, (toad_value_t){.type = TOAD_VAL_NULL}, NULL, NULL, 0, id, &id, &spec)) {
    if (env->flow != toad_FLOW_THROW && env != ts_task_execution_env(ctx)) {
      env->aborted = 1;
      copy_error(env->error_msg, sizeof(env->error_msg), ts_task_execution_env(ctx)->error_msg);
    }
    return toad_val_num(0);
  }
  return toad_val_enum(vstr_from_cstr(async_handle_type), (vstr){0}, id, 0);
}

static toad_value_t fn_async_generator(size_t n, toad_value_t *args, toad_env_t *env, void *data) {
  if (n != 1 || args[0].type != TOAD_VAL_LIST || args[0].data.list.count != 3)
    return async_throw(env, "Invalid async generator request");
  toad_value_t source = toad_list_get(args, 0);
  toad_value_t action = toad_list_get(args, 1);
  if (source.type != TOAD_VAL_COROUTINE || !source.data.coroutine.coro ||
      action.type != TOAD_VAL_INTEGER || action.data.integer < TOAD_GEN_NEXT ||
      action.data.integer > TOAD_GEN_THROW)
    return async_throw(env, "Invalid async generator or action");
  return submit_promise(n, args, env, data, TS_PROMISE_GENERATOR);
}

#define PROMISE_METHOD(name, kind)                                                                 \
  static toad_value_t fn_promise_##name(size_t n, toad_value_t *a, toad_env_t *env, void *data) {    \
    return submit_promise(n, a, env, data, kind);                                                   \
  }
PROMISE_METHOD(construct, TS_PROMISE_PENDING)
PROMISE_METHOD(resolve, TS_PROMISE_RESOLVE)
PROMISE_METHOD(reject, TS_PROMISE_REJECT)
PROMISE_METHOD(all, TS_PROMISE_ALL)
PROMISE_METHOD(all_settled, TS_PROMISE_SETTLED)
PROMISE_METHOD(race, TS_PROMISE_RACE)
PROMISE_METHOD(any, TS_PROMISE_ANY)
PROMISE_METHOD(then, TS_PROMISE_THEN)
PROMISE_METHOD(on_reject, TS_PROMISE_CATCH)
PROMISE_METHOD(finally, TS_PROMISE_FINALLY)
#undef PROMISE_METHOD

static toad_value_t fn_yield(size_t n, toad_value_t *a, toad_env_t *e, void *d) {
  toad_script_ctx_t *c = (toad_script_ctx_t *)d;
  ts_task_job_t *j = current_job(c);
  size_t saved_lock;
  int rc;
  (void)a;
  (void)e;
  if (n) return fail_task(c, TOAD_SCRIPT_ERROR_ARGUMENT, "task.yield: expected no arguments");
  if (!j || !c->executor || coro_executor_current() != c->executor)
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
  if (!j || !c->executor || coro_executor_current() != c->executor)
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
  ts_task_job_t *self = current_job(ctx);
  if (waits_for_locked(target, self)) {
    sync_mutex_unlock(&s->mutex);
    return async_throw(env, "await: cyclic task dependency");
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
    if (self) self->waiting_on = target;
    sync_mutex_unlock(&s->mutex);
    int rc = ts_task_wait_await(ctx, await, &status);
    sync_mutex_lock(&s->mutex);
    if (self) self->waiting_on = NULL;
    unlink_join_waiter_locked(target, &waiter);
    if (rc != SALTS_OK || status != SALTS_OK) {
      target->async_claimed = 0;
      sync_mutex_unlock(&s->mutex);
      return async_throw(env, "await: task wait interrupted");
    }
  } else if (target->in_flight) {
    while (target->in_flight && s->ready_head) {
      ts_task_job_t *ready_job = pop_ready_locked(s);
      int cancelled = ready_job->cancelled || s->closing ||
                      atomic_load_explicit(&ctx->closing, memory_order_acquire);
      if (cancelled) ready_job->cancelled = 1;
      else ready_job->state = TS_TASK_RUNNING;
      sync_mutex_unlock(&s->mutex);
      finish_inline(ready_job, cancelled);
      sync_mutex_lock(&s->mutex);
    }
    if (target->in_flight) {
      int prev_waiting = ctx->waiting_for_async;
      ts_task_job_t *prev_job = ts_task_current_job;
      if (self) self->waiting_on = target;
      ctx->waiting_for_async = 1;
      s->cond_waiters++;
      ts_task_current_job = NULL;
      size_t depth = ts_env_suspend_unlock_no_flush(ctx);
      while (target->in_flight) sync_cond_wait(&s->changed, &s->mutex);
      s->cond_waiters--;
      if (self) self->waiting_on = NULL;
      sync_mutex_unlock(&s->mutex);
      ts_task_current_job = prev_job;
      ts_env_resume_lock(ctx, depth);
      ctx->waiting_for_async = prev_waiting;
      sync_mutex_lock(&s->mutex);
    }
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
  if (!self || !c->executor || coro_executor_current() != c->executor)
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
  atomic_init(&s->has_ready, 0);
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
    ts_task_cancel_t signal = {0};
    (void)request_cancel_locked(&s->jobs[i], &signal);
    if (signal.wake || signal.deferred) {
      sync_mutex_unlock(&s->mutex);
      deliver_cancel(s, &signal);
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

int ts_task_register_functions(toad_script_ctx_t *c) {
  const toad_native_registration_t functions[] = {
    {TOAD_ASYNC_PROMISE_NAME, fn_promise_construct, c, TOAD_NATIVE_PRESERVE_VALUE_TYPES},
    {TOAD_ASYNC_SETTLE_NAME, fn_promise_settle, c, TOAD_NATIVE_PRESERVE_VALUE_TYPES},
    {TOAD_ASYNC_SUBMIT_NAME, fn_async_submit, c, TOAD_NATIVE_FLAG_NONE},
    {TOAD_ASYNC_GENERATOR_NAME, fn_async_generator, c, TOAD_NATIVE_FLAG_NONE},
    {TOAD_ASYNC_THEN_NAME, fn_promise_then, c, TOAD_NATIVE_FLAG_NONE},
    {TOAD_ASYNC_CATCH_NAME, fn_promise_on_reject, c, TOAD_NATIVE_FLAG_NONE},
    {TOAD_ASYNC_FINALLY_NAME, fn_promise_finally, c, TOAD_NATIVE_FLAG_NONE},
    {"Promise.resolve", fn_promise_resolve, c, TOAD_NATIVE_PRESERVE_VALUE_TYPES},
    {"Promise.reject", fn_promise_reject, c, TOAD_NATIVE_PRESERVE_VALUE_TYPES},
    {"Promise.all", fn_promise_all, c, TOAD_NATIVE_FLAG_NONE},
    {"Promise.allSettled", fn_promise_all_settled, c, TOAD_NATIVE_FLAG_NONE},
    {"Promise.race", fn_promise_race, c, TOAD_NATIVE_FLAG_NONE},
    {"Promise.any", fn_promise_any, c, TOAD_NATIVE_FLAG_NONE},
    {"task.spawn", fn_spawn, c, TOAD_NATIVE_FLAG_NONE},
    {"task.yield", fn_yield, c, TOAD_NATIVE_FLAG_NONE},
    {"task.sleep", fn_sleep, c, TOAD_NATIVE_FLAG_NONE},
    {"task.join", fn_join, c, TOAD_NATIVE_FLAG_NONE},
    {"task.status", fn_status, c, TOAD_NATIVE_FLAG_NONE},
    {"task.result", fn_result, c, TOAD_NATIVE_FLAG_NONE},
    {"task.cancel", fn_cancel, c, TOAD_NATIVE_FLAG_NONE},
    {"task.release", fn_release, c, TOAD_NATIVE_FLAG_NONE},
    {"task.active_count", fn_active, c, TOAD_NATIVE_FLAG_NONE},
  };
  return toad_env_register_funcs_checked(&c->env, functions, sizeof(functions) / sizeof(functions[0]))
             == TOAD_REGISTRATION_OK ? 0 : -1;
}

int ts_task_spawn_managed(toad_script_ctx_t *c, toad_value_t cb, ts_task_completion_fn done,
                          void *done_arg, int64_t *id) {
  return !c || !done || !id ? SALTS_EINVAL
                            : (spawn_task(c, cb, done, done_arg, 1, 0, id, NULL) ? SALTS_EINVAL : SALTS_OK);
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
