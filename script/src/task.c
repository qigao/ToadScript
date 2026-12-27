#include <toad/detail/grammar_gen.h>
#include <toad/detail/evaluation.h>
#include "task.h"
#include "worker_mod.h"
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

typedef enum {
  TS_WAIT_NONE = 0,
  TS_WAIT_DEADLINE,
  TS_WAIT_PROMISE,
  TS_WAIT_JOIN,
  TS_WAIT_WORKER
} ts_task_wait_kind_t;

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
  TS_PROMISE_FINALLY,
  TS_PROMISE_SLEEP,
  TS_PROMISE_YIELD,
  TS_PROMISE_JOIN
} ts_promise_kind_t;

typedef struct {
  ts_promise_kind_t kind;
  toad_value_t input;
  toad_env_t *caller;
} ts_promise_spec_t;

/* Each distinct handle has one owner until the aggregate consumes it. The
 * scheduler mutex protects subscriptions, pending, and winner. Input and
 * result values are touched only while the environment is locked. */
typedef struct ts_promise_group_s {
  ts_promise_kind_t kind;
  size_t bytes;
  size_t count;
  size_t pending;
  size_t winner;
  int inline_alloc;
  int continuation_stage; /* 1 when resuming after adopting an inner Promise */
  int saved_success;
  size_t saved_slot;
  toad_value_t saved_outcome;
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
  ts_task_wait_kind_t wait_kind;
  int active;
  int in_flight;
  int cancelled;
  int native_failed;
  int auto_release;
  int async_claimed;
  int deferred_wait;
  int deferred_ready;
  int in_loop_ready;
  int is_wait_slot;
  int gen_started;
  int gen_wrapping_done;
  int has_waiting_worker;
  int worker_ready;
  int64_t executor_for; /* Ticket of the constructor owning this async body. */
  ts_promise_group_t *promise;
  ts_promise_group_t *subscriber;
  /* Non-owning links, protected by the scheduler mutex. A queued resume
   * waits for its predecessor. Only the head may await a nested task. */
  struct ts_task_job_s *previous_resume, *next_resume;
  struct ts_task_job_s *waiting_on, *scan_next;
  struct ts_task_job_s *ready_next;
  struct ts_task_job_s *awaiter;      /* Single AsyncHandle consumer suspended in TS_WAIT_PROMISE */
  struct ts_task_job_s *await_target; /* Settled AsyncHandle ready to be consumed on resume */
  struct ts_task_job_s *join_waiters; /* Intrusive list of TS_PROMISE_JOIN waiters on this task */
  struct ts_task_job_s *join_next;    /* Next sibling in target->join_waiters */
  struct ts_task_job_s *join_target;  /* Terminal numeric task with readers++ held for join */
  ts_worker_handle_t waiting_worker;
  ts_loop_ready_t loop_ready;
  ts_loop_deadline_t loop_deadline;
  size_t subscription_index;
  int env_initialized;
  size_t readers;
  toad_value_t callback;
  toad_value_t coro_val;
  toad_generator_action_t resume_action;
  toad_value_t resume_input;
  toad_value_t result;
  ts_promise_group_t inline_promise;
  ts_task_completion_fn completion;
  void *completion_arg;
  toad_script_promise_t *ext_promise;
  struct ts_dispatch_call_s *native_observer;
  char error[TS_TASK_ERROR_SIZE];
  int env_cached;
  toad_env_t env;
} ts_task_job_t;

struct toad_script_promise_s {
  atomic_uint refs;
  sync_mutex_t lock;
  toad_script_ctx_t *ctx;
  int64_t ticket;
  int closed;
  int settled;
  int is_reject;
  toad_script_promise_cancel_fn on_cancel;
  void *cancel_user_data;
  uint64_t cancel_tag;
  toad_script_promise_build_fn build_fn;
  toad_script_promise_cleanup_fn cleanup_fn;
  void *user_data;
  char reject_msg[TS_TASK_ERROR_SIZE];
  ts_loop_ready_t ready_node;
};

struct ts_task_scheduler_s {
  toad_script_ctx_t *ctx;
  sync_mutex_t mutex;
  sync_cond_t changed;
  ts_task_job_t *jobs;
  ts_task_job_t *ready_head;
  ts_task_job_t *ready_tail;
  size_t capacity;       /* User task/Promise slot count: [0 .. capacity - 1] */
  size_t total_capacity; /* capacity + wait-primitive slots: [0 .. 2*capacity - 1] */
  size_t active_count;
  size_t cond_waiters;
  int64_t next_id;
  int closing;
  atomic_int has_ready;
  toad_script_dispatcher_t *dispatchers;
};

static void dispatch_on_job_settled(toad_script_ctx_t *ctx, struct ts_dispatch_call_s *obs,
                                    ts_task_job_t *j, ts_task_state_t st);
static void dispatchers_shutdown(ts_task_scheduler_t *s);
static void dispatchers_destroy(ts_task_scheduler_t *s);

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

static int is_wait_primitive(ts_promise_kind_t kind) {
  return kind == TS_PROMISE_SLEEP || kind == TS_PROMISE_YIELD || kind == TS_PROMISE_JOIN;
}

static const char *state_name(ts_task_state_t s) {
  static const char *const names[] = {
      "invalid",    "reserved",  "scheduled", "running",   "waiting", "waiting",
      "cancelling", "completed", "failed",    "cancelled", "invalid"};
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

static toad_value_t fail_task_in(toad_script_ctx_t *ctx, toad_env_t *call_env,
                                 toad_script_error_code_t code, const char *msg) {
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
  if (call_env && call_env != env) {
    call_env->aborted = 1;
    copy_error(call_env->error_msg, sizeof(call_env->error_msg), msg);
  }
  return toad_val_num(0);
}

static toad_value_t fail_task(toad_script_ctx_t *ctx, toad_script_error_code_t code,
                              const char *msg) {
  return fail_task_in(ctx, NULL, code, msg);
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
  for (size_t i = 0; i < s->total_capacity; ++i) {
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
  /* Destroy coroutine and resume values before resetting j->env, since a
   * coroutine frame may reference j->env as its parent scope. */
  toad_value_destroy(&j->coro_val);
  toad_value_destroy(&j->resume_input);
  if (j->env_initialized) {
    toad_value_destroy(&j->result);
    toad_value_destroy(&j->env.error_value);
    j->env_cached = toad_env_try_reset_child(&j->env, &j->scheduler->ctx->env);
    j->env_initialized = 0;
  } else {
    toad_value_destroy(&j->result);
  }
  release_callback(j);
}

static void destroy_job_payloads(ts_task_job_t *j) {
  toad_value_destroy(&j->coro_val);
  toad_value_destroy(&j->resume_input);
  toad_value_destroy(&j->result);
  if (j->env_initialized || j->env_cached) {
    toad_value_destroy(&j->env.error_value);
    toad_env_free(&j->env);
    j->env_initialized = 0;
    j->env_cached = 0;
  }
  release_callback(j);
}

static void clear_job_header_locked(ts_task_job_t *j) {
  ts_task_scheduler_t *s = j->scheduler;
  int wait_slot = j->is_wait_slot;
  memset(j, 0, offsetof(ts_task_job_t, env_cached));
  j->magic = TS_TASK_MAGIC;
  j->scheduler = s;
  j->is_wait_slot = wait_slot;
  j->state = TS_TASK_EMPTY;
  ts_loop_ready_init(&j->loop_ready);
  ts_loop_deadline_init(&j->loop_deadline);
}

static void init_env(ts_task_job_t *j, toad_script_ctx_t *c) {
  if (j->env_cached) {
    j->env_cached = 0;
  } else {
    toad_env_init_child(&j->env, &c->env);
  }
  j->env.eval_node = c->env.eval_node;
  j->env.exec_script_body = c->env.exec_script_body;
  j->env.try_fast_expr = c->env.try_fast_expr;
  j->env.try_fast_expr_user_data = c->env.try_fast_expr_user_data;
  j->env.safe_point = c->env.safe_point;
  j->env.safe_point_user_data = c->env.safe_point_user_data;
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

/* Forward declarations for mutually recursive scheduling & settlement paths. */
static void finish_inline(ts_task_job_t *j, int cancelled);
static void finish_and_finalize(ts_task_job_t *j, int forced);
static void publish_settlement(ts_task_job_t *j, int wait);
static void on_job_ready(void *arg);
static void on_join_ready(void *arg);
static void on_sleep_fire(void *arg);
static void on_yield_fire(void *arg);
static int post_job_to_loop(ts_task_job_t *j, ts_loop_cb_fn cb);
static toad_value_t async_throw(toad_env_t *env, const char *message);

typedef struct {
  ts_task_job_t *finish_now;
  ts_task_job_t *finish_child;
  ts_task_job_t *release_terminal;
  int has_detach_worker;
  ts_worker_handle_t detach_worker;
  ts_task_job_t *detach_worker_job;
  toad_script_promise_t *cancel_ext;
} ts_task_cancel_t;

static void ext_promise_release(toad_script_promise_t *p) {
  if (!p) return;
  if (atomic_fetch_sub_explicit(&p->refs, 1u, memory_order_acq_rel) == 1u) {
    sync_mutex_destroy(&p->lock);
    free(p);
  }
}

static void ext_promise_close(toad_script_promise_t *p, int fire_cancel) {
  toad_script_promise_cancel_fn cancel_fn = NULL;
  void *cancel_arg = NULL;
  uint64_t cancel_tag = 0;
  if (!p) return;
  sync_mutex_lock(&p->lock);
  p->closed = 1;
  p->ctx = NULL;
  if (fire_cancel && !p->settled) {
    cancel_fn = p->on_cancel;
    cancel_arg = p->cancel_user_data;
    cancel_tag = p->cancel_tag;
  }
  p->on_cancel = NULL;
  p->cancel_user_data = NULL;
  sync_mutex_unlock(&p->lock);
  if (cancel_fn) cancel_fn(cancel_arg, cancel_tag);
  ext_promise_release(p);
}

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

static void unlink_join_waiter_locked(ts_task_job_t *target, ts_task_job_t *waiter) {
  if (!target || !waiter) return;
  ts_task_job_t **link = &target->join_waiters;
  while (*link) {
    if (*link == waiter) {
      *link = waiter->join_next;
      waiter->join_next = NULL;
      return;
    }
    link = &(*link)->join_next;
  }
}

static int promise_is_combinator(ts_promise_kind_t kind) {
  return kind == TS_PROMISE_THEN || kind == TS_PROMISE_CATCH || kind == TS_PROMISE_FINALLY ||
         kind == TS_PROMISE_ALL || kind == TS_PROMISE_SETTLED || kind == TS_PROMISE_RACE ||
         kind == TS_PROMISE_ANY;
}

/* Cancel a wait-primitive child owned exclusively by a cancelling parent. */
static void cancel_owned_wait_locked(ts_task_job_t *child, ts_task_cancel_t *signal) {
  if (!child || child->state == TS_TASK_EMPTY || child->state == TS_TASK_RELEASING) return;
  child->auto_release = 1;
  if (!child->in_flight) {
    child->state = TS_TASK_RELEASING;
    signal->release_terminal = child;
    return;
  }
  if (child->cancelled) return;
  child->cancelled = 1;
  if (child->wait_kind == TS_WAIT_DEADLINE) {
    if (ts_event_loop_cancel_deadline(child->scheduler->ctx->event_loop, &child->loop_deadline)) {
      child->wait_kind = TS_WAIT_NONE;
      child->state = TS_TASK_CANCELLING;
      signal->finish_child = child;
      return;
    }
    child->state = TS_TASK_CANCELLING;
    return;
  }
  if (child->wait_kind == TS_WAIT_JOIN) {
    unlink_join_waiter_locked(child->waiting_on, child);
    child->waiting_on = NULL;
    child->wait_kind = TS_WAIT_NONE;
    child->state = TS_TASK_CANCELLING;
    signal->finish_child = child;
    return;
  }
  if (child->state != TS_TASK_RESERVED) child->state = TS_TASK_CANCELLING;
}

static int request_cancel_locked(ts_task_job_t *j, ts_task_cancel_t *signal) {
  if (!j || j->state == TS_TASK_EMPTY || j->state == TS_TASK_RELEASING || terminal(j->state) ||
      j->cancelled)
    return SALTS_EALREADY;
  j->cancelled = 1;
  if (j->ext_promise) {
    signal->cancel_ext = j->ext_promise;
    j->ext_promise = NULL;
  }

  if (j->deferred_ready) {
    unlink_ready_locked(j->scheduler, j);
    j->state = TS_TASK_CANCELLING;
    signal->finish_now = j;
    return SALTS_OK;
  }
  if (j->state == TS_TASK_DEFERRED) {
    j->deferred_wait = 0;
    j->state = TS_TASK_CANCELLING;
    signal->finish_now = j;
    return SALTS_OK;
  }
  if (j->state == TS_TASK_WAITING) {
    if (j->wait_kind == TS_WAIT_DEADLINE) {
      if (ts_event_loop_cancel_deadline(j->scheduler->ctx->event_loop, &j->loop_deadline)) {
        j->wait_kind = TS_WAIT_NONE;
        j->state = TS_TASK_CANCELLING;
        signal->finish_now = j;
      } else {
        j->state = TS_TASK_CANCELLING;
      }
      return SALTS_OK;
    }
    if (j->wait_kind == TS_WAIT_JOIN) {
      unlink_join_waiter_locked(j->waiting_on, j);
      j->waiting_on = NULL;
      j->wait_kind = TS_WAIT_NONE;
      j->state = TS_TASK_CANCELLING;
      signal->finish_now = j;
      return SALTS_OK;
    }
    if (j->wait_kind == TS_WAIT_PROMISE) {
      ts_task_job_t *target = j->waiting_on;
      j->waiting_on = NULL;
      j->wait_kind = TS_WAIT_NONE;
      if (target && target->awaiter == j) {
        target->awaiter = NULL;
        if (target->promise && is_wait_primitive(target->promise->kind)) {
          cancel_owned_wait_locked(target, signal);
        } else if (target->in_flight) {
          target->auto_release = 1;
        } else if (target->state != TS_TASK_EMPTY && target->state != TS_TASK_RELEASING) {
          target->state = TS_TASK_RELEASING;
          signal->release_terminal = target;
        }
      }
      j->state = TS_TASK_CANCELLING;
      signal->finish_now = j;
      return SALTS_OK;
    }
    if (j->wait_kind == TS_WAIT_WORKER) {
      j->wait_kind = TS_WAIT_NONE;
      if (j->has_waiting_worker) {
        signal->has_detach_worker = 1;
        signal->detach_worker = j->waiting_worker;
        signal->detach_worker_job = j;
        j->has_waiting_worker = 0;
      }
      j->state = TS_TASK_CANCELLING;
      signal->finish_now = j;
      return SALTS_OK;
    }
  }
  if (j->state != TS_TASK_RESERVED) j->state = TS_TASK_CANCELLING;
  return SALTS_OK;
}

static void release_terminal_slot(ts_task_scheduler_t *s, ts_task_job_t *slot) {
  if (!slot) return;
  ts_env_lock(s->ctx);
  reset_job_payloads(slot);
  ts_env_unlock(s->ctx);
  sync_mutex_lock(&s->mutex);
  clear_job_header_locked(slot);
  sync_mutex_unlock(&s->mutex);
}

static void deliver_cancel(ts_task_scheduler_t *s, const ts_task_cancel_t *signal) {
  if (signal->cancel_ext) ext_promise_close(signal->cancel_ext, 1);
  if (signal->has_detach_worker && s->ctx->worker_pool) {
    (void)ts_worker_await_finish(s->ctx->worker_pool, signal->detach_worker,
                                 signal->detach_worker_job, NULL);
  }
  if (signal->release_terminal) release_terminal_slot(s, signal->release_terminal);
  if (signal->finish_child) finish_and_finalize(signal->finish_child, 1);
  if (signal->finish_now) finish_and_finalize(signal->finish_now, 1);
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
        promise_item(tail->promise, 0).data.coroutine.coro != generator)
      continue;
    if (waits_for_locked(tail, current_job(s->ctx))) return -1;
    tail->next_resume = j;
    j->previous_resume = tail;
    j->promise->pending = 1;
    break;
  }
  return 0;
}

/* Admission failure restores every claim. Once submitted, a short-circuiting
 * group transfers unfinished inputs to automatic disposal. */
static void release_promise(ts_task_job_t *j, int consume) {
  ts_task_scheduler_t *s = j->scheduler;
  int on_loop = s->ctx->event_loop && ts_event_loop_is_current(s->ctx->event_loop);
  ts_task_job_t *wake_next = NULL;
  sync_mutex_lock(&s->mutex);
  ts_promise_group_t *g = j->promise;
  if (!g) {
    sync_mutex_unlock(&s->mutex);
    return;
  }
  j->promise = NULL;
  if (j->previous_resume) j->previous_resume->next_resume = j->next_resume;
  if (j->next_resume) {
    j->next_resume->previous_resume = j->previous_resume;
    if (!j->previous_resume) {
      ts_promise_group_t *next = j->next_resume->promise;
      next->pending = 0;
      if (j->next_resume->deferred_wait && !j->next_resume->cancelled && !s->closing &&
          !atomic_load_explicit(&s->ctx->closing, memory_order_acquire)) {
        j->next_resume->deferred_wait = 0;
        j->next_resume->state = TS_TASK_SCHEDULED;
        if (!on_loop) {
          push_ready_locked(s, j->next_resume);
        } else {
          j->next_resume->in_loop_ready = 1;
          wake_next = j->next_resume;
        }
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
  if (wake_next && post_job_to_loop(wake_next, on_job_ready) != 0) {
    sync_mutex_lock(&s->mutex);
    wake_next->in_loop_ready = 0;
    sync_mutex_unlock(&s->mutex);
    wake_next->native_failed = 1;
    copy_error(wake_next->error, sizeof(wake_next->error),
               "Promise: event loop rejected generator resume");
    finish_and_finalize(wake_next, 0);
  }
  toad_value_destroy(&g->saved_outcome);
  toad_value_destroy(&g->input);
  if (!g->inline_alloc) free(g);
}

/* A resolver outlives the call frame and may outlive its task. Only the
 * immutable ticket crosses that boundary. Environment serialization keeps
 * the job alive while copying the value. */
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
  if (deferred && wait && !j->cancelled) {
    j->state = TS_TASK_DEFERRED;
    j->deferred_wait = 1;
  }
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
                                  ? find_locked(s, ignored.data.enum_val.value)
                                  : NULL;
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

/* Consumes a terminal AsyncHandle target (caller holds env_mutex and has
 * already transitioned target->state = TS_TASK_RELEASING). Extracts the
 * value/exception into out_action + out_val and releases target's slot. */
static void consume_terminal_target(ts_task_scheduler_t *s, ts_task_job_t *target,
                                    toad_env_t *dst_env, toad_generator_action_t *out_action,
                                    toad_value_t *out_val) {
  ts_task_state_t st = target->state;
  *out_val = (toad_value_t){.type = TOAD_VAL_NULL};
  if (st == TS_TASK_COMPLETED) {
    *out_action = TOAD_GEN_NEXT;
    *out_val = toad_value_clone_to_env(target->result, dst_env);
  } else if (st == TS_TASK_FAILED && target->env.flow == toad_FLOW_THROW && !target->env.aborted) {
    *out_action = TOAD_GEN_THROW;
    *out_val = toad_value_clone_to_env(target->env.error_value, dst_env);
    dst_env->error_line = target->env.error_line;
    dst_env->error_column = target->env.error_column;
    copy_error(dst_env->error_msg, sizeof(dst_env->error_msg), target->error);
  } else {
    *out_action = TOAD_GEN_THROW;
    toad_value_t err = {.type = TOAD_VAL_NULL};
    const char *msg = target->error[0] ? target->error : "task was cancelled";
    if (toad_value_copy_to_env(toad_val_str(vstr_from_cstr(msg)), dst_env, &err) != 0)
      dst_env->aborted = 1;
    copy_error(dst_env->error_msg, sizeof(dst_env->error_msg), msg);
    *out_val = err;
  }
  reset_job_payloads(target);
  sync_mutex_lock(&s->mutex);
  clear_job_header_locked(target);
  sync_mutex_unlock(&s->mutex);
}

static void on_worker_wake(void *arg) {
  ts_task_job_t *j = (ts_task_job_t *)arg;
  if (!j || !j->scheduler) return;
  ts_task_scheduler_t *s = j->scheduler;
  int post = 0;
  sync_mutex_lock(&s->mutex);
  if (j->wait_kind == TS_WAIT_WORKER && !j->cancelled && !s->closing &&
      !atomic_load_explicit(&s->ctx->closing, memory_order_acquire)) {
    j->wait_kind = TS_WAIT_NONE;
    j->worker_ready = 1;
    j->state = TS_TASK_SCHEDULED;
    j->in_loop_ready = 1;
    post = 1;
  }
  sync_mutex_unlock(&s->mutex);
  if (post && post_job_to_loop(j, on_job_ready) != 0) {
    sync_mutex_lock(&s->mutex);
    j->in_loop_ready = 0;
    sync_mutex_unlock(&s->mutex);
    finish_and_finalize(j, 1);
  }
}

/* Attempts to consume or suspend job `j` on `awaitable` (AsyncHandle or
 * WorkerHandle). Returns:
 *   1 -> `j` is now suspended in TS_TASK_WAITING (caller must return without finishing)
 *   0 -> settled immediately; `j->resume_action` and `j->resume_input` are populated. */
static int try_suspend_on_awaitable(ts_task_job_t *j, toad_value_t awaitable) {
  ts_task_scheduler_t *s = j->scheduler;
  toad_script_ctx_t *c = s->ctx;

  toad_value_destroy(&j->resume_input);
  j->resume_action = TOAD_GEN_NEXT;

  if (ts_async_is_handle(awaitable)) {
    sync_mutex_lock(&s->mutex);
    ts_task_job_t *target = find_locked(s, awaitable.data.enum_val.value);
    if (!target || target == j || target->async_claimed) {
      sync_mutex_unlock(&s->mutex);
      j->resume_action = TOAD_GEN_THROW;
      if (toad_value_copy_to_env(
              toad_val_str(vstr_from_cstr("await: invalid, consumed, or already awaited AsyncHandle")),
              &j->env, &j->resume_input) != 0)
        j->env.aborted = 1;
      return 0;
    }
    if (waits_for_locked(target, j)) {
      sync_mutex_unlock(&s->mutex);
      j->resume_action = TOAD_GEN_THROW;
      if (toad_value_copy_to_env(toad_val_str(vstr_from_cstr("await: cyclic task dependency")),
                                 &j->env, &j->resume_input) != 0)
        j->env.aborted = 1;
      return 0;
    }
    target->async_claimed = 1;
    if (j->cancelled || s->closing ||
        atomic_load_explicit(&c->closing, memory_order_acquire)) {
      ts_task_cancel_t sig = {0};
      if (target->promise && is_wait_primitive(target->promise->kind)) {
        cancel_owned_wait_locked(target, &sig);
      } else if (target->in_flight) {
        target->auto_release = 1;
      } else {
        target->state = TS_TASK_RELEASING;
        sig.release_terminal = target;
      }
      sync_mutex_unlock(&s->mutex);
      deliver_cancel(s, &sig);
      j->resume_action = TOAD_GEN_THROW;
      return 0;
    }
    if (!target->in_flight) {
      ts_task_state_t saved_state = target->state;
      target->state = TS_TASK_RELEASING;
      sync_mutex_unlock(&s->mutex);
      /* Restore saved_state temporarily so consume_terminal_target reads it. */
      target->state = saved_state;
      consume_terminal_target(s, target, &j->env, &j->resume_action, &j->resume_input);
      return 0;
    }
    /* Still in flight: attach j as target's single stackless awaiter. */
    target->awaiter = j;
    j->waiting_on = target;
    j->wait_kind = TS_WAIT_PROMISE;
    j->state = TS_TASK_WAITING;
    sync_mutex_unlock(&s->mutex);
    return 1;
  }

  if (ts_worker_is_handle(awaitable)) {
    ts_worker_handle_t wh = {0};
    if (!ts_worker_extract_handle(c, awaitable, &wh)) {
      j->resume_action = TOAD_GEN_THROW;
      if (toad_value_copy_to_env(
              toad_val_str(vstr_from_cstr("worker.join: unknown or consumed WorkerHandle")),
              &j->env, &j->resume_input) != 0)
        j->env.aborted = 1;
      return 0;
    }
    sync_mutex_lock(&s->mutex);
    if (j->cancelled || s->closing ||
        atomic_load_explicit(&c->closing, memory_order_acquire)) {
      sync_mutex_unlock(&s->mutex);
      j->resume_action = TOAD_GEN_THROW;
      return 0;
    }
    j->waiting_worker = wh;
    j->has_waiting_worker = 1;
    j->wait_kind = TS_WAIT_WORKER;
    j->state = TS_TASK_WAITING;
    sync_mutex_unlock(&s->mutex);

    toad_script_status_t st = ts_worker_await_begin(c->worker_pool, wh, on_worker_wake, j);
    if (st != TOAD_SCRIPT_STATUS_OK) {
      sync_mutex_lock(&s->mutex);
      j->wait_kind = TS_WAIT_NONE;
      j->has_waiting_worker = 0;
      j->state = TS_TASK_RUNNING;
      sync_mutex_unlock(&s->mutex);
      j->resume_action = TOAD_GEN_THROW;
      const char *msg = st == TOAD_SCRIPT_STATUS_INTERRUPTED
                            ? "worker.join: interrupted"
                            : "worker.join: handle is already being joined";
      if (toad_value_copy_to_env(toad_val_str(vstr_from_cstr(msg)), &j->env, &j->resume_input) != 0)
        j->env.aborted = 1;
      return 0;
    }
    return 1;
  }

  /* Plain value: resume immediately with it. */
  j->resume_action = TOAD_GEN_NEXT;
  j->resume_input = toad_value_clone_to_env(awaitable, &j->env);
  return 0;
}

/* Consumes any pending wakeup payload (settled AsyncHandle or WorkerHandle)
 * into j->resume_action + j->resume_input before stepping a resumed job. */
static void consume_wakeup_payload(ts_task_job_t *j) {
  ts_task_scheduler_t *s = j->scheduler;
  toad_script_ctx_t *c = s->ctx;

  if (j->await_target) {
    ts_task_job_t *target = j->await_target;
    j->await_target = NULL;
    toad_value_destroy(&j->resume_input);
    consume_terminal_target(s, target, &j->env, &j->resume_action, &j->resume_input);
    return;
  }
  if (j->worker_ready) {
    j->worker_ready = 0;
    j->has_waiting_worker = 0;
    toad_value_destroy(&j->resume_input);
    ts_worker_result_t wres = {0};
    toad_script_status_t st = ts_worker_await_finish(c->worker_pool, j->waiting_worker, j, &wres);
    if (st != TOAD_SCRIPT_STATUS_OK) {
      j->resume_action = TOAD_GEN_THROW;
      const char *msg = st == TOAD_SCRIPT_STATUS_INTERRUPTED
                            ? "worker.join: interrupted"
                            : "worker.join: handle is already being joined";
      if (toad_value_copy_to_env(toad_val_str(vstr_from_cstr(msg)), &j->env, &j->resume_input) != 0)
        j->env.aborted = 1;
      return;
    }
    toad_value_t converted = ts_worker_convert_result(c, &j->env, &wres);
    if (j->env.flow == toad_FLOW_THROW) {
      j->resume_action = TOAD_GEN_THROW;
      j->resume_input = j->env.error_value;
      j->env.error_value = (toad_value_t){.type = TOAD_VAL_NULL};
      j->env.flow = toad_FLOW_NORMAL;
      j->env.error_msg[0] = '\0';
      toad_value_destroy(&converted);
    } else if (j->env.aborted) {
      toad_value_destroy(&converted);
      j->resume_action = TOAD_GEN_NEXT;
    } else {
      j->resume_action = TOAD_GEN_NEXT;
      j->resume_input = converted;
    }
  }
}

/* Stackless continuation step for .then/.catch/.finally.
 * Returns 1 if suspended awaiting an inner AsyncHandle, 0 if completed (result in *out). */
static int step_continuation(ts_task_job_t *j, toad_value_t *out) {
  ts_promise_group_t *g = j->promise;
  toad_node_t *site = g->site;
  int success;
  size_t slot;
  toad_value_t outcome;

  if (g->continuation_stage == 0) {
    outcome = promise_outcome(j, 0, &success);
    if (g->kind == TS_PROMISE_CATCH && success) {
      *out = outcome;
      return 0;
    }
    slot = g->kind == TS_PROMISE_THEN && !success ? 2 : 1;
    const toad_type_t *contract = site ? site->type_args : NULL;
    if (contract && slot == 2) contract = contract->next;
    toad_value_t cb = toad_list_get(&g->input, slot);
    if (cb.type == TOAD_VAL_FUNCTION || cb.type == TOAD_VAL_BOUND_METHOD) {
      size_t arity = cb.type == TOAD_VAL_FUNCTION
                         ? toad_func_arg_count(cb)
                         : cb.data.bound_method_val.method->data.script.arg_count;
      size_t argc = arity && g->kind != TS_PROMISE_FINALLY ? 1 : 0;
      toad_value_t arg = toad_value_borrow(outcome);
      if (site) site->type_args = contract ? contract->children : NULL;
      toad_value_t result;
      if (!eval_callable_value(cb, NULL, argc, &arg, &j->env, site, &result)) {
        toad_value_destroy(&outcome);
        *out = async_throw(&j->env, "Promise: invalid callback");
        return 0;
      }
      if (!j->env.aborted && j->env.flow == toad_FLOW_NORMAL && ts_async_is_handle(result)) {
        if (try_suspend_on_awaitable(j, result)) {
          toad_value_destroy(&result);
          g->continuation_stage = 1;
          g->saved_outcome = outcome;
          g->saved_success = success;
          g->saved_slot = slot;
          return 1;
        }
        toad_value_destroy(&result);
        if (j->resume_action == TOAD_GEN_THROW) {
          toad_value_destroy(&outcome);
          toad_value_t err = j->resume_input;
          j->resume_input = (toad_value_t){.type = TOAD_VAL_NULL};
          *out = promise_reject(&j->env, err);
          return 0;
        }
        result = j->resume_input;
        j->resume_input = (toad_value_t){.type = TOAD_VAL_NULL};
      }
      if (j->env.aborted || j->env.flow != toad_FLOW_NORMAL) {
        toad_value_destroy(&outcome);
        *out = result;
        return 0;
      }
      if (g->kind == TS_PROMISE_FINALLY) {
        toad_value_destroy(&result);
      } else {
        toad_value_destroy(&outcome);
        outcome = result;
        success = 1;
      }
    }
    if (!success) {
      *out = promise_reject(&j->env, outcome);
      return 0;
    }
    if (contract && contract->result) {
      const toad_type_t *type = contract->result;
      if ((type->name && !strcmp(type->name, "void")) ||
          !toad_check_value(type, outcome, &j->env, site, "Promise callback result")) {
        toad_value_destroy(&outcome);
        *out = (toad_value_t){.type = TOAD_VAL_NULL};
        return 0;
      }
    }
    *out = outcome;
    return 0;
  }

  /* Stage 1: resumed after awaiting inner AsyncHandle returned by callback. */
  g->continuation_stage = 0;
  outcome = g->saved_outcome;
  g->saved_outcome = (toad_value_t){.type = TOAD_VAL_NULL};
  success = g->saved_success;
  slot = g->saved_slot;
  consume_wakeup_payload(j);
  if (j->env.aborted) {
    toad_value_destroy(&outcome);
    *out = (toad_value_t){.type = TOAD_VAL_NULL};
    return 0;
  }
  if (j->resume_action == TOAD_GEN_THROW) {
    toad_value_destroy(&outcome);
    toad_value_t err = j->resume_input;
    j->resume_input = (toad_value_t){.type = TOAD_VAL_NULL};
    *out = promise_reject(&j->env, err);
    return 0;
  }
  toad_value_t result = j->resume_input;
  j->resume_input = (toad_value_t){.type = TOAD_VAL_NULL};
  if (g->kind == TS_PROMISE_FINALLY) {
    toad_value_destroy(&result);
  } else {
    toad_value_destroy(&outcome);
    outcome = result;
    success = 1;
  }
  if (!success) {
    *out = promise_reject(&j->env, outcome);
    return 0;
  }
  /* Note: site->type_args was already narrowed to contract->children above,
   * and callback return value was already checked against the callback's type
   * when it returned. For Promise.then<R>, check contract->result if present. */
  if (site && site->type_args && site->type_args->result) {
    const toad_type_t *type = site->type_args->result;
    if ((type->name && !strcmp(type->name, "void")) ||
        !toad_check_value(type, outcome, &j->env, site, "Promise callback result")) {
      toad_value_destroy(&outcome);
      *out = (toad_value_t){.type = TOAD_VAL_NULL};
      return 0;
    }
  }
  *out = outcome;
  return 0;
}

static toad_value_t build_iter_result(toad_value_t val, int done, toad_env_t *env) {
  toad_value_t entry = toad_val_iter_result(val, done);
  toad_value_destroy(&val);
  if (entry.type != TOAD_VAL_OBJECT)
    return async_throw(env, "Cannot allocate generator result");
  return entry;
}

/* Stackless step for TS_PROMISE_GENERATOR (`async function*`).
 * Returns 1 if suspended on an awaitable, 0 if completed (result in *out). */
static int step_async_generator(ts_task_job_t *j, toad_value_t *out) {
  ts_promise_group_t *g = j->promise;
  toad_coroutine_t *gen = promise_item(g, 0).data.coroutine.coro;
  toad_generator_set_stackless_await(gen, 1);

  if (j->gen_wrapping_done) {
    j->gen_wrapping_done = 0;
    consume_wakeup_payload(j);
    if (j->env.aborted) {
      *out = (toad_value_t){.type = TOAD_VAL_NULL};
      return 0;
    }
    if (j->resume_action == TOAD_GEN_THROW) {
      toad_value_t err = j->resume_input;
      j->resume_input = (toad_value_t){.type = TOAD_VAL_NULL};
      *out = promise_reject(&j->env, err);
      return 0;
    }
    toad_value_t val = j->resume_input;
    j->resume_input = (toad_value_t){.type = TOAD_VAL_NULL};
    *out = build_iter_result(val, 1, &j->env);
    return 0;
  }

  if (j->gen_started) consume_wakeup_payload(j);
  if (j->env.aborted) {
    *out = (toad_value_t){.type = TOAD_VAL_NULL};
    return 0;
  }

  for (;;) {
    toad_generator_action_t action;
    toad_value_t input;
    if (!j->gen_started) {
      j->gen_started = 1;
      action = (toad_generator_action_t)promise_item(g, 1).data.integer;
      input = promise_item(g, 2);
    } else {
      action = j->resume_action;
      input = j->resume_input;
    }
    toad_value_t val = {0};
    toad_coro_step_status_t st = toad_coro_step(gen, action, input, &j->env, &val);
    toad_value_destroy(&j->resume_input);
    j->resume_action = TOAD_GEN_NEXT;

    if (st == TOAD_STEP_AWAITING) {
      if (try_suspend_on_awaitable(j, val)) {
        toad_value_destroy(&val);
        return 1;
      }
      toad_value_destroy(&val);
      if (j->env.aborted || is_cancelled(j)) {
        *out = (toad_value_t){.type = TOAD_VAL_NULL};
        return 0;
      }
      continue;
    }
    if (st == TOAD_STEP_ERROR) {
      toad_value_destroy(&val);
      *out = (toad_value_t){.type = TOAD_VAL_NULL};
      return 0;
    }
    if (st == TOAD_STEP_DONE && ts_async_is_handle(val)) {
      if (try_suspend_on_awaitable(j, val)) {
        toad_value_destroy(&val);
        j->gen_wrapping_done = 1;
        return 1;
      }
      toad_value_destroy(&val);
      if (j->env.aborted) {
        *out = (toad_value_t){.type = TOAD_VAL_NULL};
        return 0;
      }
      if (j->resume_action == TOAD_GEN_THROW) {
        toad_value_t err = j->resume_input;
        j->resume_input = (toad_value_t){.type = TOAD_VAL_NULL};
        *out = promise_reject(&j->env, err);
        return 0;
      }
      val = j->resume_input;
      j->resume_input = (toad_value_t){.type = TOAD_VAL_NULL};
      *out = build_iter_result(val, 1, &j->env);
      return 0;
    }
    *out = build_iter_result(val, st == TOAD_STEP_DONE, &j->env);
    return 0;
  }
}

/* Stackless step for any promise job. Returns 1 if suspended, 0 if done. */
static int step_promise(ts_task_job_t *j, toad_value_t *out) {
  ts_promise_group_t *g = j->promise;
  if (g->kind == TS_PROMISE_ERROR) {
    *out = async_throw(&j->env, j->error);
    return 0;
  }
  if (g->kind == TS_PROMISE_RESOLVE || g->kind == TS_PROMISE_REJECT ||
      g->kind == TS_PROMISE_ADOPT) {
    int success = g->kind != TS_PROMISE_REJECT;
    toad_value_t input = g->input;
    g->input = (toad_value_t){.type = TOAD_VAL_NULL};
    if (g->kind == TS_PROMISE_ADOPT) input = promise_outcome(j, 0, &success);
    if (!success) {
      *out = promise_reject(&j->env, input);
      return 0;
    }
    if (g->site && !j->env.aborted &&
        !toad_check_value(g->site->type_args, input, &j->env, g->site, "Promise value")) {
      toad_value_destroy(&input);
      *out = (toad_value_t){.type = TOAD_VAL_NULL};
      return 0;
    }
    *out = input;
    return 0;
  }
  if (g->kind == TS_PROMISE_GENERATOR) return step_async_generator(j, out);
  if (g->kind == TS_PROMISE_THEN || g->kind == TS_PROMISE_CATCH ||
      g->kind == TS_PROMISE_FINALLY)
    return step_continuation(j, out);
  if (g->winner != SIZE_MAX) {
    int success;
    toad_value_t outcome = promise_outcome(j, g->winner, &success);
    if (!g->sources[g->winner]) outcome = toad_value_clone_to_env(outcome, &j->env);
    *out = success ? outcome : promise_reject(&j->env, outcome);
    return 0;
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
  if (g->kind != TS_PROMISE_ANY) {
    *out = results;
    return 0;
  }

  toad_value_t aggregate = toad_val_object();
  if (toad_map_set(&aggregate, "name", toad_val_str(vstr_from_cstr("AggregateError"))) ||
      toad_map_set(&aggregate, "errors", results)) {
    toad_value_destroy(&aggregate);
    goto failed;
  }
  toad_value_destroy(&results);
  *out = promise_reject(&j->env, aggregate);
  return 0;
failed:
  toad_value_destroy(&results);
  *out = async_throw(&j->env, "Promise: cannot store results within task memory quota");
  return 0;
}

/* Stackless step for an async function or task.spawn coroutine.
 * Returns 1 if suspended, 0 if done (result in *out). */
static int step_async_coro(ts_task_job_t *j, toad_value_t *out) {
  toad_coroutine_t *co = j->coro_val.data.coroutine.coro;
  consume_wakeup_payload(j);
  if (j->env.aborted) {
    *out = (toad_value_t){.type = TOAD_VAL_NULL};
    return 0;
  }

  for (;;) {
    toad_value_t val = {0};
    toad_coro_step_status_t st =
        toad_coro_step(co, j->resume_action, j->resume_input, &j->env, &val);
    toad_value_destroy(&j->resume_input);
    j->resume_action = TOAD_GEN_NEXT;

    if (st == TOAD_STEP_AWAITING) {
      if (try_suspend_on_awaitable(j, val)) {
        toad_value_destroy(&val);
        return 1;
      }
      toad_value_destroy(&val);
      if (j->env.aborted || is_cancelled(j)) {
        *out = (toad_value_t){.type = TOAD_VAL_NULL};
        return 0;
      }
      continue;
    }
    if (st == TOAD_STEP_ERROR) {
      toad_value_destroy(&val);
      *out = (toad_value_t){.type = TOAD_VAL_NULL};
      return 0;
    }
    *out = val;
    return 0;
  }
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
  if (j->coro_val.type == TOAD_VAL_COROUTINE) {
    size_t coro_bytes = toad_value_retained_bytes(&j->coro_val);
    if (coro_bytes == SIZE_MAX || coro_bytes > SIZE_MAX - total) return SIZE_MAX;
    total += coro_bytes;
  }
  if (j->promise) {
    if (j->promise->bytes > SIZE_MAX - total) return SIZE_MAX;
    total += j->promise->bytes;
  }
  return total;
}

static void check_task_quota(ts_task_job_t *j) {
  size_t used = task_job_bytes(j);
  if (used == SIZE_MAX || used > j->scheduler->ctx->memory_policy.max_task_bytes) {
    j->native_failed = 1;
    j->env.aborted = 1;
    copy_error(j->error, sizeof(j->error), "task result exceeded the configured memory quota");
  }
}

static int post_job_to_loop(ts_task_job_t *j, ts_loop_cb_fn cb) {
  return ts_event_loop_post_ready(j->scheduler->ctx->event_loop, &j->loop_ready, cb, j);
}

static void finish(ts_task_job_t *j, int forced) {
  ts_task_scheduler_t *s = j->scheduler;
  toad_script_ctx_t *c = s->ctx;
  int cancelled = forced || is_cancelled(j);
  int failed = j->native_failed || j->env.aborted || j->env.flow != toad_FLOW_NORMAL;
  ts_task_job_t *join_list = NULL;
  ts_task_completion_fn done = NULL;
  void *done_arg = NULL;
  toad_script_promise_t *ext = NULL;
  char err[TS_TASK_ERROR_SIZE];

  if (cancelled) copy_error(j->error, sizeof(j->error), "task was cancelled");
  else if (failed && !j->error[0]) capture_error(&j->env, j->error, sizeof(j->error));

  ts_env_lock(c);
  if (j->executor_for && (cancelled || failed)) {
    toad_value_t reason = !cancelled && !j->env.aborted && j->env.flow == toad_FLOW_THROW
                              ? j->env.error_value
                              : toad_val_str(vstr_from_cstr(j->error));
    settle_promise(c, j->executor_for, 1, reason);
  }
  if (j->promise) release_promise(j, 1);
  toad_value_destroy(&j->coro_val);
  toad_value_destroy(&j->resume_input);
  release_callback(j);
  ts_env_unlock(c);

  sync_mutex_lock(&s->mutex);
  ext = j->ext_promise;
  j->ext_promise = NULL;
  j->wait_kind = TS_WAIT_NONE;
  j->state = cancelled ? TS_TASK_CANCELLED : (failed ? TS_TASK_FAILED : TS_TASK_COMPLETED);
  join_list = j->join_waiters;
  j->join_waiters = NULL;
  for (ts_task_job_t *w = join_list; w; w = w->join_next) {
    w->waiting_on = NULL;
    w->wait_kind = TS_WAIT_NONE;
    w->join_target = j;
    j->readers++;
    w->state = TS_TASK_SCHEDULED;
    w->in_loop_ready = 1;
  }
  done = j->completion;
  done_arg = j->completion_arg;
  copy_error(err, sizeof(err), j->error);
  sync_mutex_unlock(&s->mutex);

  if (ext) ext_promise_close(ext, cancelled);

  /* Post every TS_PROMISE_JOIN waiter to the event loop to clone result/error. */
  while (join_list) {
    ts_task_job_t *w = join_list;
    join_list = w->join_next;
    w->join_next = NULL;
    if (post_job_to_loop(w, on_join_ready) != 0) {
      sync_mutex_lock(&s->mutex);
      w->in_loop_ready = 0;
      if (j->readers) j->readers--;
      w->join_target = NULL;
      sync_mutex_unlock(&s->mutex);
      finish_and_finalize(w, 1);
    }
  }

  if (done) done(c, cancelled, err, done_arg);
}

static void task_finalize(ts_task_job_t *j) {
  if (!j || !j->scheduler) return;
  ts_task_scheduler_t *s = j->scheduler;
  int on_loop = s->ctx->event_loop && ts_event_loop_is_current(s->ctx->event_loop);
  ts_task_job_t *wake_awaiter = NULL;
  ts_task_job_t *enqueue_owner = NULL;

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

  if (j->native_observer) {
    struct ts_dispatch_call_s *obs = j->native_observer;
    ts_task_state_t st = j->state;
    j->native_observer = NULL;
    j->state = TS_TASK_RELEASING;
    sync_mutex_unlock(&s->mutex);
    dispatch_on_job_settled(s->ctx, obs, j, st);
    return;
  }

  /* Wake single stackless awaiter if one suspended directly on this AsyncHandle. */
  if (j->awaiter) {
    ts_task_job_t *w = j->awaiter;
    j->awaiter = NULL;
    w->waiting_on = NULL;
    w->wait_kind = TS_WAIT_NONE;
    if (!w->cancelled && !s->closing &&
        !atomic_load_explicit(&s->ctx->closing, memory_order_acquire)) {
      w->await_target = j;
      w->state = TS_TASK_SCHEDULED;
      if (!on_loop && w->id < 0) {
        push_ready_locked(s, w);
      } else {
        w->in_loop_ready = 1;
        wake_awaiter = w;
      }
    } else {
      /* Awaiter was already cancelled; auto-dispose this terminal handle and
       * ensure the awaiter is scheduled to finalize if it was still parked. */
      if (w->in_flight && !w->in_loop_ready &&
          (w->state == TS_TASK_WAITING || w->state == TS_TASK_CANCELLING)) {
        w->state = TS_TASK_SCHEDULED;
        w->in_loop_ready = 1;
        wake_awaiter = w;
      }
      j->state = TS_TASK_RELEASING;
      sync_mutex_unlock(&s->mutex);
      ts_env_lock(s->ctx);
      reset_job_payloads(j);
      ts_env_unlock(s->ctx);
      sync_mutex_lock(&s->mutex);
      clear_job_header_locked(j);
      sync_mutex_unlock(&s->mutex);
      if (wake_awaiter && post_job_to_loop(wake_awaiter, on_job_ready) != 0) {
        sync_mutex_lock(&s->mutex);
        wake_awaiter->in_loop_ready = 0;
        sync_mutex_unlock(&s->mutex);
        finish_and_finalize(wake_awaiter, 1);
      }
      return;
    }
  }

  ts_promise_group_t *g = j->subscriber;
  if (g) {
    --g->pending;
    promise_observe_locked(g, j->subscription_index, j->state == TS_TASK_COMPLETED);
    if (promise_ready_locked(g) && g->owner && g->owner->deferred_wait && !g->owner->cancelled &&
        !s->closing && !atomic_load_explicit(&s->ctx->closing, memory_order_acquire)) {
      g->owner->deferred_wait = 0;
      g->owner->state = TS_TASK_SCHEDULED;
      if (!on_loop && promise_is_combinator(g->kind)) {
        push_ready_locked(s, g->owner);
      } else {
        g->owner->in_loop_ready = 1;
        enqueue_owner = g->owner;
      }
    }
  }

  if (j->id < 0 && s->cond_waiters > 0) sync_cond_broadcast(&s->changed);
  sync_mutex_unlock(&s->mutex);

  if (wake_awaiter && post_job_to_loop(wake_awaiter, on_job_ready) != 0) {
    sync_mutex_lock(&s->mutex);
    wake_awaiter->in_loop_ready = 0;
    wake_awaiter->await_target = NULL;
    sync_mutex_unlock(&s->mutex);
    finish_and_finalize(wake_awaiter, 1);
  }
  if (enqueue_owner && post_job_to_loop(enqueue_owner, on_job_ready) != 0) {
    sync_mutex_lock(&s->mutex);
    enqueue_owner->in_loop_ready = 0;
    sync_mutex_unlock(&s->mutex);
    enqueue_owner->native_failed = 1;
    copy_error(enqueue_owner->error, sizeof(enqueue_owner->error),
               "Promise: event loop rejected continuation");
    finish_and_finalize(enqueue_owner, 0);
  }
}

static void finish_and_finalize(ts_task_job_t *j, int forced) {
  finish(j, forced);
  task_finalize(j);
}

/* Executes one stackless quantum of job `j` on the event-loop worker thread. */
static void on_job_ready(void *arg) {
  ts_task_job_t *j = (ts_task_job_t *)arg;
  if (!j || !j->scheduler) return;
  ts_task_scheduler_t *s = j->scheduler;
  toad_script_ctx_t *c = s->ctx;

  sync_mutex_lock(&s->mutex);
  j->in_loop_ready = 0;
  if (s->closing || atomic_load_explicit(&c->closing, memory_order_acquire) || j->cancelled ||
      j->state != TS_TASK_SCHEDULED) {
    j->cancelled = 1;
    ts_task_job_t *orphan_target = j->await_target;
    j->await_target = NULL;
    int detach_worker = j->has_waiting_worker;
    ts_worker_handle_t wh = j->waiting_worker;
    j->has_waiting_worker = 0;
    j->worker_ready = 0;
    if (orphan_target) orphan_target->state = TS_TASK_RELEASING;
    sync_mutex_unlock(&s->mutex);
    if (detach_worker && c->worker_pool)
      (void)ts_worker_await_finish(c->worker_pool, wh, j, NULL);
    if (orphan_target) release_terminal_slot(s, orphan_target);
    finish_and_finalize(j, 1);
    return;
  }
  j->state = TS_TASK_RUNNING;
  sync_mutex_unlock(&s->mutex);

  ts_task_current_job = j;
  ts_env_lock(c);
  if (is_cancelled(j) || atomic_load_explicit(&c->closing, memory_order_acquire)) {
    ts_task_job_t *orphan_target = NULL;
    int detach_worker = 0;
    ts_worker_handle_t wh = {0};
    sync_mutex_lock(&s->mutex);
    orphan_target = j->await_target;
    j->await_target = NULL;
    detach_worker = j->has_waiting_worker;
    wh = j->waiting_worker;
    j->has_waiting_worker = 0;
    j->worker_ready = 0;
    if (orphan_target) orphan_target->state = TS_TASK_RELEASING;
    sync_mutex_unlock(&s->mutex);
    if (orphan_target) {
      reset_job_payloads(orphan_target);
      sync_mutex_lock(&s->mutex);
      clear_job_header_locked(orphan_target);
      sync_mutex_unlock(&s->mutex);
    }
    ts_env_unlock(c);
    if (detach_worker && c->worker_pool)
      (void)ts_worker_await_finish(c->worker_pool, wh, j, NULL);
    finish_and_finalize(j, 1);
    ts_task_current_job = NULL;
    return;
  }
  j->env.aborted = 0;
  j->env.flow = toad_FLOW_NORMAL;
  j->env.curr_nodes = 0;
  j->env.curr_loop_iterations = 0;
  j->env.curr_recursion = 0;
  j->env.error_msg[0] = '\0';

  int suspended = 0;
  if (j->promise) {
    suspended = step_promise(j, &j->result);
  } else if (j->coro_val.type == TOAD_VAL_COROUTINE) {
    suspended = step_async_coro(j, &j->result);
  } else {
    j->result = toad_call_function_value(j->callback, 0, NULL, &j->env);
  }

  if (suspended) {
    /* Suspended cleanly in TS_TASK_WAITING. Keep j->promise / j->coro_val alive. */
    toad_env_sweep_closures(&c->env);
    ts_env_unlock(c);
    ts_task_current_job = NULL;
    return;
  }

  if (j->promise) release_promise(j, 1);
  check_task_quota(j);
  toad_env_sweep_closures(&c->env);
  ts_env_unlock(c);

  finish_and_finalize(j, 0);
  ts_task_current_job = NULL;
}

static void on_sleep_fire(void *arg) {
  ts_task_job_t *j = (ts_task_job_t *)arg;
  if (!j || !j->scheduler) return;
  ts_task_scheduler_t *s = j->scheduler;
  int cancelled = 0;

  sync_mutex_lock(&s->mutex);
  if (j->wait_kind != TS_WAIT_DEADLINE) {
    /* Already cancelled and finalized by request_cancel_locked. */
    sync_mutex_unlock(&s->mutex);
    return;
  }
  j->wait_kind = TS_WAIT_NONE;
  cancelled = j->cancelled || s->closing ||
              atomic_load_explicit(&s->ctx->closing, memory_order_acquire);
  j->state = TS_TASK_RUNNING;
  sync_mutex_unlock(&s->mutex);

  if (!cancelled) j->result = (toad_value_t){.type = TOAD_VAL_NULL};
  finish_and_finalize(j, cancelled);
}

static void on_yield_fire(void *arg) {
  ts_task_job_t *j = (ts_task_job_t *)arg;
  if (!j || !j->scheduler) return;
  ts_task_scheduler_t *s = j->scheduler;
  int cancelled = 0;

  sync_mutex_lock(&s->mutex);
  j->in_loop_ready = 0;
  cancelled = j->cancelled || s->closing ||
              atomic_load_explicit(&s->ctx->closing, memory_order_acquire);
  j->state = TS_TASK_RUNNING;
  sync_mutex_unlock(&s->mutex);

  if (!cancelled) j->result = (toad_value_t){.type = TOAD_VAL_NULL};
  finish_and_finalize(j, cancelled);
}

static void on_join_ready(void *arg) {
  ts_task_job_t *j = (ts_task_job_t *)arg;
  if (!j || !j->scheduler) return;
  ts_task_scheduler_t *s = j->scheduler;
  toad_script_ctx_t *c = s->ctx;

  sync_mutex_lock(&s->mutex);
  j->in_loop_ready = 0;
  ts_task_job_t *target = j->join_target;
  j->join_target = NULL;
  int cancelled = j->cancelled || s->closing ||
                  atomic_load_explicit(&c->closing, memory_order_acquire);
  ts_task_state_t target_state = target ? target->state : TS_TASK_FAILED;
  char err[TS_TASK_ERROR_SIZE];
  copy_error(err, sizeof(err),
             (target && target->error[0]) ? target->error : "task was cancelled");
  j->state = TS_TASK_RUNNING;
  sync_mutex_unlock(&s->mutex);

  if (!cancelled && target && target_state == TS_TASK_COMPLETED) {
    ts_env_lock(c);
    if (!j->env_initialized) {
      init_env(j, c);
      j->env_initialized = 1;
    }
    if (!j->env.aborted) j->result = toad_value_clone_to_env(target->result, &j->env);
    check_task_quota(j);
    ts_env_unlock(c);
  } else if (!cancelled) {
    j->native_failed = 1;
    copy_error(j->error, sizeof(j->error), err);
  }

  if (target) {
    sync_mutex_lock(&s->mutex);
    if (target->readers) target->readers--;
    sync_mutex_unlock(&s->mutex);
  }

  finish_and_finalize(j, cancelled);
}

/* Plain values and settled handles commit before returning to script. In
 * particular race([p, value]) must respect a resolver called just above it. */
static void finish_inline(ts_task_job_t *j, int cancelled) {
  if (cancelled) {
    ts_task_scheduler_t *s = j->scheduler;
    sync_mutex_lock(&s->mutex);
    ts_task_job_t *orphan_target = j->await_target;
    j->await_target = NULL;
    if (orphan_target) orphan_target->state = TS_TASK_RELEASING;
    sync_mutex_unlock(&s->mutex);
    if (orphan_target) release_terminal_slot(s, orphan_target);
  }
  if (!cancelled && !j->native_failed) {
    ts_task_job_t *prev_job = ts_task_current_job;
    ts_task_current_job = j;
    j->env.aborted = 0;
    j->env.flow = toad_FLOW_NORMAL;
    j->env.curr_nodes = 0;
    j->env.curr_loop_iterations = 0;
    j->env.curr_recursion = 0;
    j->env.error_msg[0] = '\0';
    int suspended = 0;
    if (j->promise) {
      suspended = step_promise(j, &j->result);
    } else if (j->coro_val.type == TOAD_VAL_COROUTINE) {
      suspended = step_async_coro(j, &j->result);
    } else {
      j->result = toad_call_function_value(j->callback, 0, NULL, &j->env);
    }
    ts_task_current_job = prev_job;
    if (suspended) return;
    if (j->promise) release_promise(j, 1);
    check_task_quota(j);
  }
  finish_and_finalize(j, cancelled);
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
    if (j) j->in_loop_ready = 1;
    sync_mutex_unlock(&s->mutex);
    if (!j) return;
    if (post_job_to_loop(j, on_job_ready) != 0) {
      sync_mutex_lock(&s->mutex);
      j->in_loop_ready = 0;
      sync_mutex_unlock(&s->mutex);
      j->native_failed = 1;
      copy_error(j->error, sizeof(j->error), "Promise: event loop rejected continuation");
      finish_inline(j, 0);
    }
  }
}

static void publish_settlement(ts_task_job_t *j, int wait) {
  if (wait) {
    /* Adopted target is still in flight; task_finalize of source will wake j. */
    return;
  }
  finish_inline(j, 0);
}

static int can_use_async_coro(toad_value_t cb) {
  if (cb.type != TOAD_VAL_FUNCTION || !cb.data.function.body) return 0;
  if (cb.flags & TOAD_FUNC_FLAG_PROMISE_SETTLER) return 0;
  if (toad_func_arg_count(cb) != 0) return 0;
  const toad_node_t *body = cb.data.function.body;
  if (body->type == TOAD_NODE_BLOCK && body->data.block.is_generator) return 0;
  return 1;
}

static int spawn_task(toad_script_ctx_t *c, toad_value_t cb, ts_task_completion_fn done,
                      void *done_arg, int drop, int64_t id, int64_t *out,
                      const ts_promise_spec_t *promise) {
  ts_task_scheduler_t *s = c ? c->task_scheduler : NULL;
  ts_task_job_t *j = NULL;
  int rc = 0;

  if (!s || !c->event_loop) {
    fail_task(c, TOAD_SCRIPT_ERROR_STATE, "task.spawn: event loop is unavailable");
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
  j->native_failed = 0;
  j->env_initialized = 0;
  j->readers = 0;
  j->error[0] = '\0';
  s->active_count++;
  *out = id;
  sync_mutex_unlock(&s->mutex);

  /* Slot stays RESERVED with in_flight == 1 while initializing private env. */
  if (!promise) attach_closure(c, cb);
  init_env(j, c);
  if (j->env.aborted) {
    fail_task(c, TOAD_SCRIPT_ERROR_OOM, j->env.error_msg);
    goto rollback;
  }
  if (promise) {
    if (prepare_promise(j, promise) != 0) goto rollback;
  } else if (can_use_async_coro(cb)) {
    j->coro_val = toad_async_coro_create(cb, &j->env);
    if (j->env.aborted || j->coro_val.type != TOAD_VAL_COROUTINE) {
      fail_task(c, TOAD_SCRIPT_ERROR_OOM,
                j->env.error_msg[0] ? j->env.error_msg : "task.spawn: cannot create coroutine");
      goto rollback;
    }
    j->resume_action = TOAD_GEN_NEXT;
  }

  int on_loop = c->event_loop && ts_event_loop_is_current(c->event_loop);
  sync_mutex_lock(&s->mutex);
  j->env_initialized = 1;
  int combinator = promise && promise_is_combinator(j->promise->kind);
  int is_gen = promise && j->promise->kind == TS_PROMISE_GENERATOR;
  int deferred_pending = promise && j->promise->kind == TS_PROMISE_PENDING;
  int deferred_wait =
      (combinator || is_gen || (promise && j->promise->kind == TS_PROMISE_ADOPT)) &&
      !promise_ready_locked(j->promise);
  int is_async_fn = !promise && id < 0 && j->coro_val.type == TOAD_VAL_COROUTINE;
  int deferred_ready = (combinator || is_gen || is_async_fn) && !deferred_wait && !on_loop;
  int ready = promise && (promise->kind == TS_PROMISE_RESOLVE ||
                          promise->kind == TS_PROMISE_REJECT ||
                          (promise->kind == TS_PROMISE_PENDING && promise_ready_locked(j->promise)));
  int cancelled = j->cancelled;
  int need_post = 0;
  if (!cancelled) {
    if (deferred_pending || deferred_wait) {
      j->state = TS_TASK_DEFERRED;
      j->deferred_wait = deferred_wait;
    } else if (ready) {
      j->state = TS_TASK_RUNNING;
    } else if (deferred_ready) {
      j->state = TS_TASK_SCHEDULED;
      push_ready_locked(s, j);
    } else {
      j->state = TS_TASK_SCHEDULED;
      j->in_loop_ready = 1;
      need_post = 1;
    }
  }
  sync_mutex_unlock(&s->mutex);

  if (cancelled || ready) {
    finish_inline(j, cancelled);
    return 0;
  }
  if (!need_post) return 0;

  rc = post_job_to_loop(j, on_job_ready);
  if (rc == 0) return 0;

  sync_mutex_lock(&s->mutex);
  j->in_loop_ready = 0;
  sync_mutex_unlock(&s->mutex);

rollback:
  /* No event-loop callback will run. Restore input handles before freeing slot. */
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

  if (rc == 0) return -1; /* Admission already reported the error. */
  fail_task(c, TOAD_SCRIPT_ERROR_STATE, "task.spawn: event loop rejected the task");
  return -1;
}

/* Allocates a lightweight wait-primitive slot in [capacity .. total_capacity-1]
 * for task.sleep / task.yield / task.join so awaiting them inside an async
 * task does not consume the user task capacity quota. */
static ts_task_job_t *alloc_wait_slot(toad_script_ctx_t *c, toad_env_t *call_env,
                                      ts_promise_kind_t kind, const char *who) {
  ts_task_scheduler_t *s = c ? c->task_scheduler : NULL;
  if (!s || !c->event_loop) {
    fail_task_in(c, call_env, TOAD_SCRIPT_ERROR_STATE, "event loop is unavailable");
    return NULL;
  }
  int64_t id = async_id();
  if (!id) {
    fail_task_in(c, call_env, TOAD_SCRIPT_ERROR_STATE, "async handle space exhausted");
    return NULL;
  }

  sync_mutex_lock(&s->mutex);
  if (s->closing || atomic_load_explicit(&c->closing, memory_order_acquire)) {
    sync_mutex_unlock(&s->mutex);
    fail_task_in(c, call_env, TOAD_SCRIPT_ERROR_STATE, "context is closing");
    return NULL;
  }
  ts_task_job_t *j = NULL;
  for (size_t i = s->capacity; i < s->total_capacity; ++i) {
    if (s->jobs[i].state == TS_TASK_EMPTY && !s->jobs[i].in_flight && s->jobs[i].readers == 0) {
      j = &s->jobs[i];
      j->state = TS_TASK_RESERVED;
      break;
    }
  }
  if (!j) {
    sync_mutex_unlock(&s->mutex);
    char msg[128];
    snprintf(msg, sizeof(msg), "%s: wait registry capacity exhausted", who);
    fail_task_in(c, call_env, TOAD_SCRIPT_ERROR_STATE, msg);
    return NULL;
  }
  j->id = id;
  j->active = 1;
  j->in_flight = 1;
  j->result = (toad_value_t){.type = TOAD_VAL_NULL};
  j->inline_promise.kind = kind;
  j->inline_promise.inline_alloc = 1;
  j->inline_promise.owner = j;
  j->inline_promise.sources = &j->inline_promise.inline_source;
  j->inline_promise.winner = SIZE_MAX;
  j->promise = &j->inline_promise;
  s->active_count++;
  sync_mutex_unlock(&s->mutex);
  return j;
}

static void rollback_wait_slot(ts_task_job_t *j) {
  ts_task_scheduler_t *s = j->scheduler;
  j->promise = NULL;
  reset_job_payloads(j);
  sync_mutex_lock(&s->mutex);
  deactivate_locked(s, j);
  clear_job_header_locked(j);
  sync_mutex_unlock(&s->mutex);
}

static toad_value_t fn_spawn(size_t n, toad_value_t *a, toad_env_t *e, void *d) {
  toad_script_ctx_t *c = (toad_script_ctx_t *)d;
  int64_t id = 0;
  if (n != 1 || a[0].type != TOAD_VAL_FUNCTION)
    return fail_task_in(c, e, TOAD_SCRIPT_ERROR_ARGUMENT,
                        "task.spawn: expected one function argument");
  if (spawn_task(c, a[0], NULL, NULL, 0, 0, &id, NULL) != 0) {
    if (e && !e->aborted && e->flow == toad_FLOW_NORMAL) {
      e->aborted = 1;
      copy_error(e->error_msg, sizeof(e->error_msg), ts_task_execution_env(c)->error_msg);
    }
    return toad_val_num(0);
  }
  return toad_val_int(id);
}

static toad_value_t async_throw(toad_env_t *env, const char *message) {
  toad_value_t error = {.type = TOAD_VAL_NULL};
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
  static toad_value_t fn_promise_##name(size_t n, toad_value_t *a, toad_env_t *env, void *data) { \
    return submit_promise(n, a, env, data, kind);                                                  \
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

/* Returns a Promise (AsyncHandle) that resolves after one event-loop turn. */
static toad_value_t fn_yield(size_t n, toad_value_t *a, toad_env_t *e, void *d) {
  toad_script_ctx_t *c = (toad_script_ctx_t *)d;
  (void)a;
  if (n) return fail_task_in(c, e, TOAD_SCRIPT_ERROR_ARGUMENT, "task.yield: expected no arguments");
  ts_task_job_t *j = alloc_wait_slot(c, e, TS_PROMISE_YIELD, "task.yield");
  if (!j) return toad_val_num(0);

  ts_task_scheduler_t *s = c->task_scheduler;
  int64_t id = j->id;
  sync_mutex_lock(&s->mutex);
  j->state = TS_TASK_SCHEDULED;
  j->in_loop_ready = 1;
  sync_mutex_unlock(&s->mutex);

  if (post_job_to_loop(j, on_yield_fire) != 0) {
    sync_mutex_lock(&s->mutex);
    j->in_loop_ready = 0;
    sync_mutex_unlock(&s->mutex);
    rollback_wait_slot(j);
    return fail_task_in(c, e, TOAD_SCRIPT_ERROR_STATE, "task.yield: event loop rejected yield");
  }
  return toad_val_enum(vstr_from_cstr(async_handle_type), (vstr){0}, id, 0);
}

/* Returns a Promise (AsyncHandle) that resolves after `ms` milliseconds. */
static toad_value_t fn_sleep(size_t n, toad_value_t *a, toad_env_t *e, void *d) {
  toad_script_ctx_t *c = (toad_script_ctx_t *)d;
  uint64_t ms = 0;
  if (n != 1 || as_u64(a[0], &ms) || ms > TS_TASK_MAX_SLEEP_MS)
    return fail_task_in(c, e, TOAD_SCRIPT_ERROR_ARGUMENT,
                        "task.sleep: expected milliseconds between 0 and 4294967294");
  ts_task_job_t *j = alloc_wait_slot(c, e, TS_PROMISE_SLEEP, "task.sleep");
  if (!j) return toad_val_num(0);

  ts_task_scheduler_t *s = c->task_scheduler;
  int64_t id = j->id;
  sync_mutex_lock(&s->mutex);
  j->state = TS_TASK_WAITING;
  j->wait_kind = TS_WAIT_DEADLINE;
  sync_mutex_unlock(&s->mutex);

  if (ts_event_loop_schedule_deadline(c->event_loop, &j->loop_deadline, ms, on_sleep_fire, j) !=
      0) {
    sync_mutex_lock(&s->mutex);
    j->wait_kind = TS_WAIT_NONE;
    sync_mutex_unlock(&s->mutex);
    rollback_wait_slot(j);
    return fail_task_in(c, e, TOAD_SCRIPT_ERROR_STATE, "task.sleep: event loop rejected timer");
  }
  return toad_val_enum(vstr_from_cstr(async_handle_type), (vstr){0}, id, 0);
}

/* Returns a Promise (AsyncHandle) that resolves with the joined task's result
 * or rejects when the target task fails or is cancelled. */
static toad_value_t fn_join(size_t n, toad_value_t *a, toad_env_t *e, void *d) {
  toad_script_ctx_t *c = (toad_script_ctx_t *)d;
  ts_task_scheduler_t *s = c->task_scheduler;
  ts_task_job_t *self = current_job(c);
  int64_t target_id = 0;
  if (n != 1 || as_id(a[0], &target_id))
    return fail_task_in(c, e, TOAD_SCRIPT_ERROR_ARGUMENT, "task.join: expected a positive task id");

  ts_task_job_t *j = alloc_wait_slot(c, e, TS_PROMISE_JOIN, "task.join");
  if (!j) return toad_val_num(0);
  int64_t handle_id = j->id;

  sync_mutex_lock(&s->mutex);
  ts_task_job_t *target = find_locked(s, target_id);
  if (!target || target == self || waits_for_locked(target, self)) {
    sync_mutex_unlock(&s->mutex);
    rollback_wait_slot(j);
    return fail_task_in(c, e, TOAD_SCRIPT_ERROR_ARGUMENT, "task.join: invalid task id");
  }

  if (terminal(target->state)) {
    ts_task_state_t target_state = target->state;
    char err[TS_TASK_ERROR_SIZE];
    copy_error(err, sizeof(err), target->error[0] ? target->error : "task was cancelled");
    if (target_state == TS_TASK_COMPLETED) {
      target->readers++;
      sync_mutex_unlock(&s->mutex);
      init_env(j, c);
      j->env_initialized = 1;
      if (!j->env.aborted) j->result = toad_value_clone_to_env(target->result, &j->env);
      check_task_quota(j);
      sync_mutex_lock(&s->mutex);
      if (target->readers) target->readers--;
      sync_mutex_unlock(&s->mutex);
      finish_and_finalize(j, 0);
    } else {
      sync_mutex_unlock(&s->mutex);
      j->native_failed = 1;
      copy_error(j->error, sizeof(j->error), err);
      finish_and_finalize(j, 0);
    }
    return toad_val_enum(vstr_from_cstr(async_handle_type), (vstr){0}, handle_id, 0);
  }

  j->join_next = target->join_waiters;
  target->join_waiters = j;
  j->waiting_on = target;
  j->wait_kind = TS_WAIT_JOIN;
  j->state = TS_TASK_WAITING;
  sync_mutex_unlock(&s->mutex);
  return toad_val_enum(vstr_from_cstr(async_handle_type), (vstr){0}, handle_id, 0);
}

static toad_value_t fn_status(size_t n, toad_value_t *a, toad_env_t *e, void *d) {
  toad_script_ctx_t *c = (toad_script_ctx_t *)d;
  int64_t id = 0;
  const char *r = "invalid";
  if (n != 1 || as_id(a[0], &id))
    return fail_task_in(c, e, TOAD_SCRIPT_ERROR_ARGUMENT,
                        "task.status: expected a positive task id");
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
  if (n != 1 || as_id(a[0], &id))
    return fail_task_in(c, e, TOAD_SCRIPT_ERROR_ARGUMENT,
                        "task.result: expected a positive task id");
  sync_mutex_lock(&s->mutex);
  ts_task_job_t *j = find_locked(s, id);
  if (!j || j->state != TS_TASK_COMPLETED) {
    sync_mutex_unlock(&s->mutex);
    return fail_task_in(c, e, TOAD_SCRIPT_ERROR_STATE, "task.result: task is not complete");
  }
  j->readers++;
  sync_mutex_unlock(&s->mutex);

  v = toad_value_clone_to_env(j->result, e ? e : ts_task_execution_env(c));

  sync_mutex_lock(&s->mutex);
  if (j->readers) j->readers--;
  sync_mutex_unlock(&s->mutex);
  return v;
}

toad_value_t ts_async_await(toad_script_ctx_t *ctx, toad_env_t *env, toad_value_t handle) {
  ts_task_scheduler_t *s = ctx->task_scheduler;
  int on_loop = ctx->event_loop && ts_event_loop_is_current(ctx->event_loop);
  if (!s) return async_throw(env, "await: event loop is unavailable");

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

  if (target->in_flight && on_loop) {
    /* Cannot block the single-threaded event loop from a non-async callback. */
    target->async_claimed = 0;
    sync_mutex_unlock(&s->mutex);
    return async_throw(env, "await: cannot block event loop from synchronous callback; use async function");
  }

  if (target->in_flight) {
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
    result = async_throw(env, target->error[0] ? target->error : "task was cancelled");
  }
  reset_job_payloads(target);
  sync_mutex_lock(&s->mutex);
  clear_job_header_locked(target);
  sync_mutex_unlock(&s->mutex);
  return result;
}

static toad_value_t fn_cancel(size_t n, toad_value_t *a, toad_env_t *e, void *d) {
  toad_script_ctx_t *c = (toad_script_ctx_t *)d;
  int64_t id = 0;
  if (n == 1 && ts_async_is_handle(a[0])) id = a[0].data.enum_val.value;
  else if (n != 1 || as_id(a[0], &id))
    return fail_task_in(c, e, TOAD_SCRIPT_ERROR_ARGUMENT,
                        "task.cancel: expected a task id or AsyncHandle");
  return toad_val_bool(request_cancel_by_id(c->task_scheduler, id) == SALTS_OK);
}

static toad_value_t fn_release(size_t n, toad_value_t *a, toad_env_t *e, void *d) {
  toad_script_ctx_t *c = (toad_script_ctx_t *)d;
  ts_task_scheduler_t *s = c->task_scheduler;
  int64_t id = 0;
  if (n == 1 && ts_async_is_handle(a[0])) id = a[0].data.enum_val.value;
  else if (n != 1 || as_id(a[0], &id))
    return fail_task_in(c, e, TOAD_SCRIPT_ERROR_ARGUMENT,
                        "task.release: expected a task id or AsyncHandle");

  sync_mutex_lock(&s->mutex);
  ts_task_job_t *j = find_locked(s, id);
  if (!j || !terminal(j->state) || j->in_flight || j->readers != 0 || j->join_waiters != NULL ||
      j->async_claimed) {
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
  return n ? fail_task_in(c, e, TOAD_SCRIPT_ERROR_ARGUMENT,
                          "task.active_count: expected no arguments")
           : toad_val_int((int64_t)toad_script_task_active_count(c));
}

int ts_task_scheduler_init(toad_script_ctx_t *c, size_t cap) {
  ts_task_scheduler_t *s;
  if (!c || !cap || cap > TS_TASK_MAX_CAPACITY) return -1;
  size_t total = cap * 2;
  s = (ts_task_scheduler_t *)calloc(1, sizeof(*s));
  if (!s) return -1;
  s->jobs = (ts_task_job_t *)calloc(total, sizeof(*s->jobs));
  if (!s->jobs) {
    free(s);
    return -1;
  }
  s->ctx = c;
  s->capacity = cap;
  s->total_capacity = total;
  atomic_init(&s->has_ready, 0);
  sync_mutex_init(&s->mutex);
  sync_cond_init(&s->changed);
  for (size_t i = 0; i < total; ++i) {
    s->jobs[i].magic = TS_TASK_MAGIC;
    s->jobs[i].scheduler = s;
    s->jobs[i].is_wait_slot = i >= cap ? 1 : 0;
    ts_loop_ready_init(&s->jobs[i].loop_ready);
    ts_loop_deadline_init(&s->jobs[i].loop_deadline);
  }
  c->task_scheduler = s;
  return 0;
}

void ts_task_scheduler_shutdown(toad_script_ctx_t *c) {
  ts_task_scheduler_t *s;
  if (!c || !c->task_scheduler) return;
  s = c->task_scheduler;
  dispatchers_shutdown(s);
  sync_mutex_lock(&s->mutex);
  s->closing = 1;
  for (size_t i = 0; i < s->total_capacity; ++i) {
    ts_task_cancel_t signal = {0};
    (void)request_cancel_locked(&s->jobs[i], &signal);
    if (signal.finish_now || signal.finish_child || signal.release_terminal ||
        signal.has_detach_worker || signal.cancel_ext) {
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
  for (size_t i = 0; i < s->total_capacity; ++i) {
    if (s->jobs[i].ext_promise) {
      ext_promise_close(s->jobs[i].ext_promise, 0);
      s->jobs[i].ext_promise = NULL;
    }
    if (s->jobs[i].native_observer) {
      struct ts_dispatch_call_s *obs = s->jobs[i].native_observer;
      s->jobs[i].native_observer = NULL;
      dispatch_on_job_settled(c, obs, &s->jobs[i], TS_TASK_CANCELLED);
    }
    destroy_job_payloads(&s->jobs[i]);
    clear_job_header_locked(&s->jobs[i]);
  }
  dispatchers_destroy(s);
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
  return toad_env_register_funcs_checked(&c->env, functions,
                                         sizeof(functions) / sizeof(functions[0])) ==
                 TOAD_REGISTRATION_OK
             ? 0
             : -1;
}

int ts_task_spawn_managed(toad_script_ctx_t *c, toad_value_t cb, ts_task_completion_fn done,
                          void *done_arg, int64_t *id) {
  return !c || !done || !id
             ? SALTS_EINVAL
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
  for (size_t i = 0; i < s->total_capacity; ++i) {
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
  for (size_t i = 0; i < s->total_capacity; ++i) {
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
  size_t old_total;

  if (!c || !c->task_scheduler || !cap || cap > TS_TASK_MAX_CAPACITY) {
    if (c) ctx_error(c, TOAD_SCRIPT_ERROR_ARGUMENT, "task capacity must be between 1 and 65536");
    return -1;
  }
  size_t new_total = cap * 2;
  new_jobs = (ts_task_job_t *)calloc(new_total, sizeof(*new_jobs));
  if (!new_jobs) {
    ctx_error(c, TOAD_SCRIPT_ERROR_OOM, "out of memory resizing task registry");
    return -1;
  }
  s = c->task_scheduler;
  for (size_t i = 0; i < new_total; ++i) {
    new_jobs[i].magic = TS_TASK_MAGIC;
    new_jobs[i].scheduler = s;
    new_jobs[i].is_wait_slot = i >= cap ? 1 : 0;
    ts_loop_ready_init(&new_jobs[i].loop_ready);
    ts_loop_deadline_init(&new_jobs[i].loop_deadline);
  }

  sync_mutex_lock(&s->mutex);
  if (s->closing || s->active_count != 0) {
    sync_mutex_unlock(&s->mutex);
    free(new_jobs);
    ctx_error(c, TOAD_SCRIPT_ERROR_STATE, "cannot resize task registry while tasks are active");
    return -1;
  }
  for (size_t i = 0; i < s->total_capacity; ++i) {
    if (s->jobs[i].in_flight || s->jobs[i].readers != 0 || s->jobs[i].id < 0 ||
        s->jobs[i].state == TS_TASK_RELEASING) {
      sync_mutex_unlock(&s->mutex);
      free(new_jobs);
      ctx_error(c, TOAD_SCRIPT_ERROR_STATE, "cannot resize task registry while tasks are active");
      return -1;
    }
  }
  old_jobs = s->jobs;
  old_total = s->total_capacity;
  s->jobs = new_jobs;
  s->capacity = cap;
  s->total_capacity = new_total;
  sync_mutex_unlock(&s->mutex);

  for (size_t i = 0; i < old_total; ++i) destroy_job_payloads(&old_jobs[i]);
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
  for (size_t i = 0; i < s->total_capacity; ++i) n += s->jobs[i].state == TS_TASK_FAILED;
  sync_mutex_unlock(&s->mutex);
  return n;
}

/* =========================================================================
 * External Promise Bridge
 * ========================================================================= */

static void on_ext_promise_settle(void *arg) {
  toad_script_promise_t *p = (toad_script_promise_t *)arg;
  toad_script_ctx_t *ctx = NULL;
  int64_t ticket = 0;
  int closed = 0;
  int is_reject = 0;
  toad_script_promise_build_fn build_fn = NULL;
  toad_script_promise_cleanup_fn cleanup_fn = NULL;
  void *user_data = NULL;
  char reject_msg[TS_TASK_ERROR_SIZE];

  sync_mutex_lock(&p->lock);
  closed = p->closed;
  ctx = p->ctx;
  ticket = p->ticket;
  is_reject = p->is_reject;
  build_fn = p->build_fn;
  cleanup_fn = p->cleanup_fn;
  user_data = p->user_data;
  memcpy(reject_msg, p->reject_msg, sizeof(reject_msg));
  p->build_fn = NULL;
  p->cleanup_fn = NULL;
  p->user_data = NULL;
  sync_mutex_unlock(&p->lock);

  if (closed || !ctx || atomic_load_explicit(&ctx->closing, memory_order_acquire)) {
    if (cleanup_fn) cleanup_fn(user_data);
    ext_promise_release(p);
    return;
  }

  ts_env_lock(ctx);
  toad_value_t value = (toad_value_t){.type = TOAD_VAL_NULL};
  int reject = is_reject;
  if (reject) {
    const char *msg = reject_msg[0] ? reject_msg : "external async operation failed";
    value = toad_val_str(vstr_from_cstr(msg));
  } else if (build_fn) {
    int prev_aborted = ctx->env.aborted;
    toad_flow_t prev_flow = ctx->env.flow;
    char prev_error[sizeof(ctx->env.error_msg)];
    memcpy(prev_error, ctx->env.error_msg, sizeof(prev_error));
    ctx->env.aborted = 0;
    ctx->env.flow = toad_FLOW_NORMAL;
    ctx->env.error_msg[0] = '\0';
    int rc = build_fn(&ctx->env, user_data, &value);
    if (rc != 0 || ctx->env.aborted || ctx->env.flow != toad_FLOW_NORMAL) {
      char err_buf[TS_TASK_ERROR_SIZE];
      if (ctx->env.error_msg[0]) copy_error(err_buf, sizeof(err_buf), ctx->env.error_msg);
      else copy_error(err_buf, sizeof(err_buf), "external promise value build failed");
      toad_value_destroy(&value);
      toad_value_destroy(&ctx->env.error_value);
      reject = 1;
      value = toad_val_str(vstr_from_cstr(err_buf));
    }
    ctx->env.aborted = prev_aborted;
    ctx->env.flow = prev_flow;
    memcpy(ctx->env.error_msg, prev_error, sizeof(prev_error));
  }
  if (cleanup_fn) cleanup_fn(user_data);
  settle_promise(ctx, ticket, reject, value);
  toad_value_destroy(&value);
  toad_env_sweep_closures(&ctx->env);
  ts_env_unlock(ctx);
  ext_promise_release(p);
}

toad_script_status_t toad_script_promise_create(
    toad_env_t *env,
    toad_script_promise_cancel_fn on_cancel,
    void *cancel_user_data,
    uint64_t cancel_tag,
    toad_script_promise_t **out_promise,
    toad_value_t *out_handle) {
  toad_script_ctx_t *c;
  ts_task_scheduler_t *s;
  toad_script_promise_t *p;
  ts_task_job_t *j = NULL;
  int64_t id;

  if (out_promise) *out_promise = NULL;
  if (out_handle) *out_handle = (toad_value_t){.type = TOAD_VAL_NULL};
  if (!env || !out_promise || !out_handle) return TOAD_SCRIPT_STATUS_INVALID_ARGUMENT;

  c = ts_script_ctx_from_env(env);
  if (!c || !c->task_scheduler || !c->event_loop) return TOAD_SCRIPT_STATUS_INVALID_STATE;
  s = c->task_scheduler;

  id = async_id();
  if (!id) return TOAD_SCRIPT_STATUS_LIMIT_EXCEEDED;

  p = (toad_script_promise_t *)calloc(1u, sizeof(*p));
  if (!p) return TOAD_SCRIPT_STATUS_OUT_OF_MEMORY;
  atomic_init(&p->refs, 2u); /* 1 for task slot, 1 for caller producer handle */
  sync_mutex_init(&p->lock);
  if (!p->lock) {
    free(p);
    return TOAD_SCRIPT_STATUS_OUT_OF_MEMORY;
  }
  p->ctx = c;
  p->ticket = id;
  p->on_cancel = on_cancel;
  p->cancel_user_data = cancel_user_data;
  p->cancel_tag = cancel_tag;
  ts_loop_ready_init(&p->ready_node);

  sync_mutex_lock(&s->mutex);
  if (s->closing || atomic_load_explicit(&c->closing, memory_order_acquire)) {
    sync_mutex_unlock(&s->mutex);
    sync_mutex_destroy(&p->lock);
    free(p);
    return TOAD_SCRIPT_STATUS_INVALID_STATE;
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
    sync_mutex_destroy(&p->lock);
    free(p);
    return TOAD_SCRIPT_STATUS_LIMIT_EXCEEDED;
  }
  j->id = id;
  j->result = toad_val_num(0);
  j->active = 1;
  j->in_flight = 1;
  j->cancelled = 0;
  j->native_failed = 0;
  j->env_initialized = 0;
  j->readers = 0;
  j->error[0] = '\0';
  j->ext_promise = p;
  s->active_count++;
  sync_mutex_unlock(&s->mutex);

  init_env(j, c);
  if (j->env.aborted) {
    sync_mutex_lock(&s->mutex);
    j->ext_promise = NULL;
    j->env_initialized = 1;
    j->state = TS_TASK_RELEASING;
    sync_mutex_unlock(&s->mutex);
    reset_job_payloads(j);
    sync_mutex_lock(&s->mutex);
    deactivate_locked(s, j);
    clear_job_header_locked(j);
    sync_mutex_unlock(&s->mutex);
    sync_mutex_destroy(&p->lock);
    free(p);
    return TOAD_SCRIPT_STATUS_OUT_OF_MEMORY;
  }

  ts_promise_group_t *g = &j->inline_promise;
  memset(g, 0, sizeof(*g));
  g->inline_alloc = 1;
  g->sources = &g->inline_source;
  g->owner = j;
  g->kind = TS_PROMISE_PENDING;
  g->count = 1;
  g->pending = 1;
  g->winner = SIZE_MAX;
  g->bytes = sizeof(ts_promise_group_t) + sizeof(ts_task_job_t *);
  g->input = (toad_value_t){.type = TOAD_VAL_NULL};
  j->promise = g;

  sync_mutex_lock(&s->mutex);
  j->env_initialized = 1;
  j->state = TS_TASK_DEFERRED;
  sync_mutex_unlock(&s->mutex);

  *out_promise = p;
  *out_handle = toad_val_enum(vstr_from_cstr(async_handle_type), (vstr){0}, id, 0);
  return TOAD_SCRIPT_STATUS_OK;
}

static toad_script_status_t ext_promise_post_settlement(
    toad_script_promise_t *p,
    int is_reject,
    toad_script_promise_build_fn build_value,
    toad_script_promise_cleanup_fn cleanup,
    void *user_data,
    const char *reject_message) {
  int posted = 0;
  if (!p) {
    if (cleanup) cleanup(user_data);
    return TOAD_SCRIPT_STATUS_INVALID_ARGUMENT;
  }

  sync_mutex_lock(&p->lock);
  if (!p->closed && !p->settled && p->ctx && p->ctx->event_loop) {
    p->settled = 1;
    p->is_reject = is_reject;
    p->on_cancel = NULL;
    p->cancel_user_data = NULL;
    p->build_fn = build_value;
    p->cleanup_fn = cleanup;
    p->user_data = user_data;
    if (is_reject) copy_error(p->reject_msg, sizeof(p->reject_msg), reject_message);
    (void)atomic_fetch_add_explicit(&p->refs, 1u, memory_order_relaxed);
    if (ts_event_loop_post_ready(p->ctx->event_loop, &p->ready_node, on_ext_promise_settle, p) ==
        0) {
      posted = 1;
    } else {
      (void)atomic_fetch_sub_explicit(&p->refs, 1u, memory_order_relaxed);
      p->build_fn = NULL;
      p->cleanup_fn = NULL;
      p->user_data = NULL;
    }
  }
  sync_mutex_unlock(&p->lock);

  if (!posted && cleanup) cleanup(user_data);
  ext_promise_release(p);
  return posted ? TOAD_SCRIPT_STATUS_OK : TOAD_SCRIPT_STATUS_INVALID_STATE;
}

toad_script_status_t toad_script_promise_resolve(
    toad_script_promise_t *promise,
    toad_script_promise_build_fn build_value,
    toad_script_promise_cleanup_fn cleanup,
    void *user_data) {
  return ext_promise_post_settlement(promise, 0, build_value, cleanup, user_data, NULL);
}

toad_script_status_t toad_script_promise_reject(
    toad_script_promise_t *promise,
    const char *error_message) {
  return ext_promise_post_settlement(promise, 1, NULL, NULL, NULL,
                                     error_message ? error_message
                                                   : "external async operation failed");
}

void toad_script_promise_abandon(toad_script_promise_t *promise) {
  if (!promise) return;
  (void)ext_promise_post_settlement(promise, 1, NULL, NULL, NULL,
                                    "external async operation abandoned");
}

/* ============================================================================
 * External Async Dispatch Bridge (native threads -> Toad event loop)
 * ============================================================================ */

enum {
  TS_DISPATCH_MAX_ARGS = 8,
  TS_DISPATCH_MAX_HANDLERS = 256
};

struct toad_script_dispatcher_s {
  atomic_uint refs;
  sync_mutex_t lock;
  toad_script_ctx_t *ctx;
  toad_script_dispatcher_shutdown_fn on_shutdown;
  void *shutdown_user_data;
  toad_value_t *handlers;
  uint8_t *handler_occupied;
  uint32_t handler_count;
  uint32_t handler_capacity;
  uint32_t active_calls;
  int closed;
  int shutdown_notified;
  int handlers_destroyed;
  toad_script_dispatcher_t *next;
};

typedef struct ts_dispatch_call_s {
  ts_loop_ready_t ready_node;
  toad_script_dispatcher_t *dispatcher;
  uint32_t handler_id;
  size_t max_args;
  toad_script_dispatch_args_fn build_args;
  toad_script_dispatch_done_fn on_done;
  void *user_data;
} ts_dispatch_call_t;

static void dispatcher_release_internal(toad_script_dispatcher_t *d) {
  if (!d) return;
  if (atomic_fetch_sub_explicit(&d->refs, 1u, memory_order_acq_rel) == 1u) {
    free(d->handlers);
    free(d->handler_occupied);
    sync_mutex_destroy(&d->lock);
    free(d);
  }
}

static void dispatcher_destroy_stolen_handlers(toad_value_t *handlers, uint8_t *occupied,
                                               uint32_t count) {
  if (handlers) {
    for (uint32_t i = 0; i < count; ++i) {
      if (!occupied || occupied[i]) toad_value_destroy(&handlers[i]);
    }
    free(handlers);
  }
  free(occupied);
}

static void dispatch_call_finish_locked_env(ts_dispatch_call_t *call, int env_locked) {
  toad_script_dispatcher_t *d = call->dispatcher;
  toad_value_t *stolen = NULL;
  uint8_t *stolen_occ = NULL;
  uint32_t stolen_count = 0;

  sync_mutex_lock(&d->lock);
  if (d->active_calls > 0u) d->active_calls--;
  if (env_locked && d->closed && d->active_calls == 0u && !d->handlers_destroyed && d->handlers) {
    stolen = d->handlers;
    stolen_occ = d->handler_occupied;
    stolen_count = d->handler_count;
    d->handlers = NULL;
    d->handler_occupied = NULL;
    d->handler_count = 0u;
    d->handler_capacity = 0u;
    d->handlers_destroyed = 1;
  }
  sync_mutex_unlock(&d->lock);

  if (stolen || stolen_occ) dispatcher_destroy_stolen_handlers(stolen, stolen_occ, stolen_count);
  free(call);
  dispatcher_release_internal(d);
}

static void dispatch_settle_from_job(toad_script_ctx_t *ctx, ts_dispatch_call_t *call,
                                     ts_task_job_t *j, ts_task_state_t st) {
  toad_script_status_t status = TOAD_SCRIPT_STATUS_OK;
  const toad_value_t *val = NULL;
  const char *err_msg = NULL;

  if (st == TS_TASK_COMPLETED) {
    status = TOAD_SCRIPT_STATUS_OK;
    val = &j->result;
  } else if (st == TS_TASK_CANCELLED) {
    status = TOAD_SCRIPT_STATUS_INTERRUPTED;
    err_msg = j->error[0] ? j->error : "task was cancelled";
  } else {
    status = TOAD_SCRIPT_STATUS_RUNTIME_ERROR;
    if (j->env.flow == toad_FLOW_THROW && !j->env.aborted) {
      val = &j->env.error_value;
    }
    err_msg = j->error[0] ? j->error : "async handler failed";
  }

  if (call->on_done) {
    call->on_done(&ctx->env, status, val, err_msg, call->user_data);
  }
  reset_job_payloads(j);
  sync_mutex_lock(&ctx->task_scheduler->mutex);
  clear_job_header_locked(j);
  sync_mutex_unlock(&ctx->task_scheduler->mutex);
  toad_env_sweep_closures(&ctx->env);
  dispatch_call_finish_locked_env(call, 1);
}

static void dispatch_observe_handle(toad_script_ctx_t *ctx, ts_dispatch_call_t *call,
                                    toad_value_t handle) {
  ts_task_scheduler_t *s = ctx->task_scheduler;
  unsigned depth = 0u;

  while (ts_async_is_handle(handle)) {
    if (++depth > 64u) {
      if (call->on_done) {
        call->on_done(&ctx->env, TOAD_SCRIPT_STATUS_RUNTIME_ERROR, NULL,
                      "async handler Promise nesting depth exceeded", call->user_data);
      }
      dispatch_call_finish_locked_env(call, 1);
      return;
    }
    sync_mutex_lock(&s->mutex);
    ts_task_job_t *target = find_locked(s, handle.data.enum_val.value);
    if (!target || target->async_claimed) {
      sync_mutex_unlock(&s->mutex);
      if (call->on_done) {
        call->on_done(&ctx->env, TOAD_SCRIPT_STATUS_RUNTIME_ERROR, NULL,
                      "async handler returned invalid or already-awaited Promise",
                      call->user_data);
      }
      dispatch_call_finish_locked_env(call, 1);
      return;
    }
    target->async_claimed = 1;
    if (target->in_flight) {
      target->native_observer = call;
      sync_mutex_unlock(&s->mutex);
      return;
    }
    ts_task_state_t st = target->state;
    target->state = TS_TASK_RELEASING;
    sync_mutex_unlock(&s->mutex);

    if (st == TS_TASK_COMPLETED && ts_async_is_handle(target->result)) {
      toad_value_t next_handle = target->result;
      target->result = (toad_value_t){.type = TOAD_VAL_NULL};
      reset_job_payloads(target);
      sync_mutex_lock(&s->mutex);
      clear_job_header_locked(target);
      sync_mutex_unlock(&s->mutex);
      handle = next_handle;
      continue;
    }

    dispatch_settle_from_job(ctx, call, target, st);
    return;
  }

  if (call->on_done) {
    call->on_done(&ctx->env, TOAD_SCRIPT_STATUS_OK, &handle, NULL, call->user_data);
  }
  toad_value_destroy(&handle);
  toad_env_sweep_closures(&ctx->env);
  dispatch_call_finish_locked_env(call, 1);
}

static void dispatch_on_job_settled(toad_script_ctx_t *ctx, struct ts_dispatch_call_s *obs,
                                    ts_task_job_t *j, ts_task_state_t st) {
  if (!ctx || !obs) return;
  ts_env_lock(ctx);
  if (st == TS_TASK_COMPLETED && ts_async_is_handle(j->result)) {
    toad_value_t next_handle = j->result;
    j->result = (toad_value_t){.type = TOAD_VAL_NULL};
    reset_job_payloads(j);
    sync_mutex_lock(&ctx->task_scheduler->mutex);
    clear_job_header_locked(j);
    sync_mutex_unlock(&ctx->task_scheduler->mutex);
    dispatch_observe_handle(ctx, obs, next_handle);
    ts_env_unlock(ctx);
    return;
  }
  dispatch_settle_from_job(ctx, obs, j, st);
  ts_env_unlock(ctx);
}

static void on_dispatch_ready(void *arg) {
  ts_dispatch_call_t *call = (ts_dispatch_call_t *)arg;
  toad_script_dispatcher_t *d = call->dispatcher;
  toad_script_ctx_t *ctx = NULL;
  toad_value_t handler = (toad_value_t){.type = TOAD_VAL_NULL};

  sync_mutex_lock(&d->lock);
  if (!d->closed && d->ctx && call->handler_id < d->handler_count && !d->handlers_destroyed &&
      d->handler_occupied && d->handler_occupied[call->handler_id]) {
    ctx = d->ctx;
    handler = d->handlers[call->handler_id];
  }
  sync_mutex_unlock(&d->lock);

  if (!ctx || atomic_load_explicit(&ctx->closing, memory_order_acquire)) {
    if (call->on_done) {
      call->on_done(NULL, TOAD_SCRIPT_STATUS_INTERRUPTED, NULL, "dispatcher closed",
                    call->user_data);
    }
    dispatch_call_finish_locked_env(call, 0);
    return;
  }

  ts_env_lock(ctx);

  /* Re-check after acquiring env lock in case close raced between lock drops. */
  sync_mutex_lock(&d->lock);
  int closed_now = d->closed || d->handlers_destroyed || call->handler_id >= d->handler_count ||
                   !d->handler_occupied || !d->handler_occupied[call->handler_id];
  if (!closed_now) handler = d->handlers[call->handler_id];
  sync_mutex_unlock(&d->lock);

  if (closed_now || atomic_load_explicit(&ctx->closing, memory_order_acquire)) {
    if (call->on_done) {
      call->on_done(&ctx->env, TOAD_SCRIPT_STATUS_INTERRUPTED, NULL, "dispatcher closed",
                    call->user_data);
    }
    dispatch_call_finish_locked_env(call, 1);
    ts_env_unlock(ctx);
    return;
  }

  /* Save and isolate top-level env execution state (matches timer.c). */
  int saved_aborted = ctx->env.aborted;
  toad_flow_t saved_flow = ctx->env.flow;
  toad_value_t saved_exception = ctx->env.error_value;
  ctx->env.error_value = (toad_value_t){.type = TOAD_VAL_NULL};
  int saved_line = ctx->env.error_line;
  int saved_col = ctx->env.error_column;
  int saved_last_line = ctx->env.last_line;
  int saved_last_col = ctx->env.last_column;
  uint32_t saved_nodes = ctx->env.curr_nodes;
  uint32_t saved_loops = ctx->env.curr_loop_iterations;
  uint32_t saved_rec = ctx->env.curr_recursion;
  char saved_error[sizeof(ctx->env.error_msg)];
  memcpy(saved_error, ctx->env.error_msg, sizeof(saved_error));

  ctx->env.aborted = 0;
  ctx->env.flow = toad_FLOW_NORMAL;
  ctx->env.curr_nodes = 0;
  ctx->env.curr_loop_iterations = 0;
  ctx->env.curr_recursion = 0;
  ctx->env.error_msg[0] = '\0';

  toad_value_t args[TS_DISPATCH_MAX_ARGS];
  size_t argc = 0u;
  int build_rc = 0;
  if (call->build_args) {
    argc = call->max_args;
    build_rc = call->build_args(&ctx->env, call->user_data, args, &argc);
    if (build_rc != 0 || argc > call->max_args) {
      if (build_rc == 0) argc = 0u;
      build_rc = -1;
    }
  }

  toad_value_t ret = (toad_value_t){.type = TOAD_VAL_NULL};
  int failed = 0;
  toad_value_t err_val = (toad_value_t){.type = TOAD_VAL_NULL};
  char err_msg[TS_TASK_ERROR_SIZE];
  err_msg[0] = '\0';

  if (build_rc == 0) {
    ret = toad_call_function_value(handler, argc, argc > 0u ? args : NULL, &ctx->env);
    for (size_t i = 0; i < argc; ++i) toad_value_destroy(&args[i]);
    if (ctx->env.aborted || ctx->env.flow != toad_FLOW_NORMAL) {
      failed = 1;
      if (ctx->env.flow == toad_FLOW_THROW && !ctx->env.aborted) {
        err_val = ctx->env.error_value;
        ctx->env.error_value = (toad_value_t){.type = TOAD_VAL_NULL};
      }
      copy_error(err_msg, sizeof(err_msg),
                 ctx->env.error_msg[0] ? ctx->env.error_msg : "handler threw an exception");
    }
  }

  /* Restore outer env state before settling or observing async handle. */
  toad_value_destroy(&ctx->env.error_value);
  ctx->env.error_value = saved_exception;
  ctx->env.error_line = saved_line;
  ctx->env.error_column = saved_col;
  ctx->env.last_line = saved_last_line;
  ctx->env.last_column = saved_last_col;
  ctx->env.aborted = saved_aborted;
  ctx->env.flow = saved_flow;
  ctx->env.curr_nodes = saved_nodes;
  ctx->env.curr_loop_iterations = saved_loops;
  ctx->env.curr_recursion = saved_rec;
  memcpy(ctx->env.error_msg, saved_error, sizeof(ctx->env.error_msg));

  if (build_rc != 0) {
    if (call->on_done) {
      call->on_done(&ctx->env, TOAD_SCRIPT_STATUS_INTERRUPTED, NULL, "dispatch aborted",
                    call->user_data);
    }
    toad_env_sweep_closures(&ctx->env);
    dispatch_call_finish_locked_env(call, 1);
    ts_env_unlock(ctx);
    return;
  }

  if (failed) {
    toad_value_destroy(&ret);
    if (call->on_done) {
      call->on_done(&ctx->env, TOAD_SCRIPT_STATUS_RUNTIME_ERROR,
                    err_val.type != TOAD_VAL_NULL ? &err_val : NULL, err_msg, call->user_data);
    }
    toad_value_destroy(&err_val);
    toad_env_sweep_closures(&ctx->env);
    dispatch_call_finish_locked_env(call, 1);
    ts_env_unlock(ctx);
    return;
  }

  if (ts_async_is_handle(ret)) {
    dispatch_observe_handle(ctx, call, ret);
    ts_env_unlock(ctx);
    return;
  }

  if (call->on_done) {
    call->on_done(&ctx->env, TOAD_SCRIPT_STATUS_OK, &ret, NULL, call->user_data);
  }
  toad_value_destroy(&ret);
  toad_env_sweep_closures(&ctx->env);
  dispatch_call_finish_locked_env(call, 1);
  ts_env_unlock(ctx);
}

static void dispatchers_shutdown(ts_task_scheduler_t *s) {
  typedef struct {
    toad_script_dispatcher_t *d;
    toad_script_dispatcher_shutdown_fn fn;
    void *ud;
  } shutdown_item_t;
  shutdown_item_t stack_items[16];
  shutdown_item_t *items = stack_items;
  size_t cap = 16u;
  size_t count = 0u;

  sync_mutex_lock(&s->mutex);
  for (toad_script_dispatcher_t *d = s->dispatchers; d; d = d->next) {
    toad_script_dispatcher_shutdown_fn fn = NULL;
    void *ud = NULL;
    sync_mutex_lock(&d->lock);
    d->closed = 1;
    d->ctx = NULL;
    if (!d->shutdown_notified && d->on_shutdown) {
      d->shutdown_notified = 1;
      fn = d->on_shutdown;
      ud = d->shutdown_user_data;
      (void)atomic_fetch_add_explicit(&d->refs, 1u, memory_order_relaxed);
    }
    sync_mutex_unlock(&d->lock);
    if (fn) {
      if (count == cap) {
        size_t next_cap = cap * 2u;
        shutdown_item_t *grown = (shutdown_item_t *)calloc(next_cap, sizeof(*grown));
        if (grown) {
          memcpy(grown, items, count * sizeof(*grown));
          if (items != stack_items) free(items);
          items = grown;
          cap = next_cap;
        }
      }
      if (count < cap) {
        items[count++] = (shutdown_item_t){d, fn, ud};
      } else {
        dispatcher_release_internal(d);
      }
    }
  }
  sync_mutex_unlock(&s->mutex);

  for (size_t i = 0; i < count; ++i) {
    items[i].fn(items[i].ud);
    dispatcher_release_internal(items[i].d);
  }
  if (items != stack_items) free(items);
}

static void dispatchers_destroy(ts_task_scheduler_t *s) {
  toad_script_dispatcher_t *d = s->dispatchers;
  s->dispatchers = NULL;
  while (d) {
    toad_script_dispatcher_t *next = d->next;
    d->next = NULL;
    toad_value_t *stolen = NULL;
    uint8_t *stolen_occ = NULL;
    uint32_t stolen_count = 0u;
    sync_mutex_lock(&d->lock);
    d->closed = 1;
    d->ctx = NULL;
    if (!d->handlers_destroyed && d->handlers) {
      stolen = d->handlers;
      stolen_occ = d->handler_occupied;
      stolen_count = d->handler_count;
      d->handlers = NULL;
      d->handler_occupied = NULL;
      d->handler_count = 0u;
      d->handler_capacity = 0u;
      d->handlers_destroyed = 1;
    }
    sync_mutex_unlock(&d->lock);
    if (stolen || stolen_occ) dispatcher_destroy_stolen_handlers(stolen, stolen_occ, stolen_count);
    dispatcher_release_internal(d);
    d = next;
  }
}

toad_script_dispatcher_t *toad_script_dispatcher_acquire(
    toad_env_t *env,
    toad_script_dispatcher_shutdown_fn on_shutdown,
    void *shutdown_user_data) {
  toad_script_ctx_t *ctx = ts_script_ctx_from_env(env);
  if (!ctx || !ctx->task_scheduler || !ctx->event_loop) return NULL;
  ts_task_scheduler_t *s = ctx->task_scheduler;

  toad_script_dispatcher_t *d = (toad_script_dispatcher_t *)calloc(1u, sizeof(*d));
  if (!d) return NULL;
  /* Two initial refs: one for the caller, one for the scheduler's list. */
  atomic_init(&d->refs, 2u);
  sync_mutex_init(&d->lock);
  d->ctx = ctx;
  d->on_shutdown = on_shutdown;
  d->shutdown_user_data = shutdown_user_data;

  sync_mutex_lock(&s->mutex);
  if (s->closing || atomic_load_explicit(&ctx->closing, memory_order_acquire)) {
    sync_mutex_unlock(&s->mutex);
    sync_mutex_destroy(&d->lock);
    free(d);
    return NULL;
  }
  d->next = s->dispatchers;
  s->dispatchers = d;
  sync_mutex_unlock(&s->mutex);
  return d;
}

toad_script_status_t toad_script_dispatcher_register_handler(
    toad_script_dispatcher_t *d,
    const toad_value_t *callable,
    uint32_t *out_handler_id) {
  if (!d || !callable || !out_handler_id) return TOAD_SCRIPT_STATUS_INVALID_ARGUMENT;
  if (!(callable->type == TOAD_VAL_FUNCTION ||
        (callable->type == TOAD_VAL_BOUND_METHOD && callable->data.bound_method_val.method))) {
    return TOAD_SCRIPT_STATUS_INVALID_ARGUMENT;
  }

  sync_mutex_lock(&d->lock);
  if (d->closed || !d->ctx || d->handlers_destroyed) {
    sync_mutex_unlock(&d->lock);
    return TOAD_SCRIPT_STATUS_INVALID_STATE;
  }
  toad_script_ctx_t *ctx = d->ctx;
  uint32_t reuse_id = UINT32_MAX;
  for (uint32_t i = 0; i < d->handler_count; ++i) {
    if (d->handler_occupied && !d->handler_occupied[i]) {
      reuse_id = i;
      break;
    }
  }
  if (reuse_id == UINT32_MAX) {
    if (d->handler_count >= TS_DISPATCH_MAX_HANDLERS) {
      sync_mutex_unlock(&d->lock);
      return TOAD_SCRIPT_STATUS_LIMIT_EXCEEDED;
    }
    if (d->handler_count == d->handler_capacity) {
      uint32_t next_cap = d->handler_capacity ? d->handler_capacity * 2u : 8u;
      if (next_cap > TS_DISPATCH_MAX_HANDLERS) next_cap = TS_DISPATCH_MAX_HANDLERS;
      toad_value_t *grown = (toad_value_t *)realloc(d->handlers, next_cap * sizeof(*grown));
      if (!grown) {
        sync_mutex_unlock(&d->lock);
        return TOAD_SCRIPT_STATUS_OUT_OF_MEMORY;
      }
      d->handlers = grown;
      uint8_t *grown_occ = (uint8_t *)realloc(d->handler_occupied, next_cap * sizeof(*grown_occ));
      if (!grown_occ) {
        sync_mutex_unlock(&d->lock);
        return TOAD_SCRIPT_STATUS_OUT_OF_MEMORY;
      }
      d->handler_occupied = grown_occ;
      d->handler_capacity = next_cap;
    }
  }
  toad_value_t cloned = toad_value_clone_to_env(*callable, &ctx->env);
  if (ctx->env.aborted) {
    toad_value_destroy(&cloned);
    sync_mutex_unlock(&d->lock);
    return TOAD_SCRIPT_STATUS_OUT_OF_MEMORY;
  }
  if (cloned.type == TOAD_VAL_FUNCTION) attach_closure(ctx, cloned);
  uint32_t id = (reuse_id != UINT32_MAX) ? reuse_id : d->handler_count++;
  d->handlers[id] = cloned;
  d->handler_occupied[id] = 1u;
  sync_mutex_unlock(&d->lock);

  *out_handler_id = id;
  return TOAD_SCRIPT_STATUS_OK;
}

typedef struct {
  ts_loop_ready_t ready_node;
  toad_script_dispatcher_t *dispatcher;
  uint32_t handler_id;
} ts_dispatch_unreg_t;

static void on_dispatch_unregister_ready(void *arg) {
  ts_dispatch_unreg_t *u = (ts_dispatch_unreg_t *)arg;
  toad_script_dispatcher_t *d = u->dispatcher;
  toad_script_ctx_t *ctx = NULL;

  sync_mutex_lock(&d->lock);
  ctx = d->ctx;
  sync_mutex_unlock(&d->lock);

  if (ctx && !atomic_load_explicit(&ctx->closing, memory_order_acquire)) {
    ts_env_lock(ctx);
    toad_value_t victim = (toad_value_t){.type = TOAD_VAL_NULL};
    int had = 0;
    sync_mutex_lock(&d->lock);
    if (!d->handlers_destroyed && u->handler_id < d->handler_count &&
        d->handler_occupied && d->handler_occupied[u->handler_id]) {
      victim = d->handlers[u->handler_id];
      d->handlers[u->handler_id] = (toad_value_t){.type = TOAD_VAL_NULL};
      d->handler_occupied[u->handler_id] = 0u;
      had = 1;
    }
    sync_mutex_unlock(&d->lock);
    if (had) {
      toad_value_destroy(&victim);
      toad_env_sweep_closures(&ctx->env);
    }
    ts_env_unlock(ctx);
  }

  free(u);
  dispatcher_release_internal(d);
}

void toad_script_dispatcher_unregister_handler(
    toad_script_dispatcher_t *d,
    uint32_t handler_id) {
  if (!d) return;
  ts_dispatch_unreg_t *u = (ts_dispatch_unreg_t *)calloc(1u, sizeof(*u));
  if (!u) return;
  ts_loop_ready_init(&u->ready_node);
  u->dispatcher = d;
  u->handler_id = handler_id;

  sync_mutex_lock(&d->lock);
  if (d->closed || !d->ctx || !d->ctx->event_loop || d->handlers_destroyed ||
      handler_id >= d->handler_count || !d->handler_occupied || !d->handler_occupied[handler_id]) {
    sync_mutex_unlock(&d->lock);
    free(u);
    return;
  }
  (void)atomic_fetch_add_explicit(&d->refs, 1u, memory_order_relaxed);
  if (ts_event_loop_post_ready(d->ctx->event_loop, &u->ready_node,
                               on_dispatch_unregister_ready, u) != 0) {
    sync_mutex_unlock(&d->lock);
    free(u);
    dispatcher_release_internal(d);
    return;
  }
  sync_mutex_unlock(&d->lock);
}

toad_script_status_t toad_script_dispatcher_call(
    toad_script_dispatcher_t *d,
    uint32_t handler_id,
    toad_script_dispatch_args_fn build_args,
    size_t max_args,
    toad_script_dispatch_done_fn on_done,
    void *user_data) {
  if (!d || max_args > TS_DISPATCH_MAX_ARGS) return TOAD_SCRIPT_STATUS_INVALID_ARGUMENT;

  ts_dispatch_call_t *call = (ts_dispatch_call_t *)calloc(1u, sizeof(*call));
  if (!call) return TOAD_SCRIPT_STATUS_OUT_OF_MEMORY;
  ts_loop_ready_init(&call->ready_node);
  call->dispatcher = d;
  call->handler_id = handler_id;
  call->max_args = max_args;
  call->build_args = build_args;
  call->on_done = on_done;
  call->user_data = user_data;

  sync_mutex_lock(&d->lock);
  if (d->closed || !d->ctx || !d->ctx->event_loop || d->handlers_destroyed ||
      handler_id >= d->handler_count || !d->handler_occupied || !d->handler_occupied[handler_id]) {
    sync_mutex_unlock(&d->lock);
    free(call);
    return TOAD_SCRIPT_STATUS_INVALID_STATE;
  }
  (void)atomic_fetch_add_explicit(&d->refs, 1u, memory_order_relaxed);
  d->active_calls++;
  if (ts_event_loop_post_ready(d->ctx->event_loop, &call->ready_node, on_dispatch_ready, call) !=
      0) {
    d->active_calls--;
    sync_mutex_unlock(&d->lock);
    free(call);
    dispatcher_release_internal(d);
    return TOAD_SCRIPT_STATUS_INVALID_STATE;
  }
  sync_mutex_unlock(&d->lock);
  return TOAD_SCRIPT_STATUS_OK;
}

void toad_script_dispatcher_close(toad_script_dispatcher_t *d) {
  if (!d) return;
  toad_value_t *stolen = NULL;
  uint8_t *stolen_occ = NULL;
  uint32_t stolen_count = 0u;
  toad_script_ctx_t *ctx = NULL;
  int detach = 0;

  sync_mutex_lock(&d->lock);
  d->closed = 1;
  d->shutdown_notified = 1;
  ctx = d->ctx;
  if (ctx && d->active_calls == 0u && !d->handlers_destroyed) {
    stolen = d->handlers;
    stolen_occ = d->handler_occupied;
    stolen_count = d->handler_count;
    d->handlers = NULL;
    d->handler_occupied = NULL;
    d->handler_count = 0u;
    d->handler_capacity = 0u;
    d->handlers_destroyed = 1;
    detach = 1;
  }
  sync_mutex_unlock(&d->lock);

  if (stolen || stolen_occ) dispatcher_destroy_stolen_handlers(stolen, stolen_occ, stolen_count);

  if (detach && ctx && ctx->task_scheduler) {
    ts_task_scheduler_t *s = ctx->task_scheduler;
    int removed = 0;
    sync_mutex_lock(&s->mutex);
    toad_script_dispatcher_t **pp = &s->dispatchers;
    while (*pp) {
      if (*pp == d) {
        *pp = d->next;
        d->next = NULL;
        removed = 1;
        break;
      }
      pp = &(*pp)->next;
    }
    sync_mutex_unlock(&s->mutex);
    if (removed) dispatcher_release_internal(d);
  }
}

void toad_script_dispatcher_release(toad_script_dispatcher_t *d) {
  dispatcher_release_internal(d);
}
