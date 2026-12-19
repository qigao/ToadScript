#include "timer.h"
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <toad/engine.h>
#include <toad/detail/evaluation.h>

enum { TS_TIMER_MAX_CAPACITY = 65536, TS_TIMER_ERROR_SIZE = 256 };
#define TS_TIMER_MAX_DELAY_MS ((uint64_t)UINT_MAX - 1U)
#define TS_TIMER_U64_EXCLUSIVE_LIMIT 18446744073709551616.0

typedef enum {
  T_EMPTY = 0,
  T_RESERVED,
  T_SCHEDULED,
  T_PENDING,
  T_RUNNING,
  T_CANCELLING,
  T_COMPLETED,
  T_CANCELLED,
  T_FAILED
} tstate;

typedef enum { T_AFTER, T_EVERY } tkind;

typedef struct ts_timer_job_s {
  struct ts_timer_scheduler_s *s;
  int64_t id;
  tkind kind;
  tstate state;
  int active;
  int in_flight;
  int cancelled;
  int await_active;
  coro_executor_await_t await;
  uint64_t interval;
  toad_value_t callback;
  char error[TS_TIMER_ERROR_SIZE];
} tjob;

struct ts_timer_scheduler_s {
  toad_script_ctx_t *ctx;
  sync_mutex_t mutex;
  tjob *jobs;
  size_t capacity;
  size_t active_count;
  int64_t next_id;
  int closing;
};

static int term(tstate s) {
  return s == T_COMPLETED || s == T_CANCELLED || s == T_FAILED || s == T_EMPTY;
}

static const char *state_name(tstate s) {
  static const char *const names[] = {"invalid",   "reserved",   "scheduled",
                                      "pending",   "running",    "cancelling",
                                      "completed", "cancelled",  "failed"};
  return (size_t)s < sizeof(names) / sizeof(names[0]) ? names[s] : "invalid";
}

static void cp(char *d, size_t n, const char *m) {
  if (d && n) snprintf(d, n, "%s", m ? m : "");
}

static void failctx(toad_script_ctx_t *c, toad_script_error_code_t e, const char *m) {
  c->error_code = e;
  cp(c->error_msg, sizeof(c->error_msg), m);
  c->env.aborted = 1;
  cp(c->env.error_msg, sizeof(c->env.error_msg), m);
}

static void dropcb(tjob *j) {
  if (j->callback.type == TOAD_VAL_FUNCTION && j->callback.ownership == TOAD_VALUE_OWNED &&
      j->callback.data.function.closure_env) {
    toad_env_release(j->callback.data.function.closure_env);
    j->callback.data.function.closure_env = NULL;
    j->callback.ownership = TOAD_VALUE_BORROWED;
  }
  memset(&j->callback, 0, sizeof(j->callback));
}

static void keepcb(tjob *j) {
  if (j->callback.type == TOAD_VAL_FUNCTION && j->callback.data.function.closure_env) {
    toad_env_retain(j->callback.data.function.closure_env);
    j->callback.ownership = TOAD_VALUE_OWNED;
  }
}

static int val_u64(toad_value_t v, uint64_t *o) {
  if (v.type == TOAD_VAL_INTEGER && v.data.integer >= 0) {
    *o = (uint64_t)v.data.integer;
    return 0;
  }
  if (v.type == TOAD_VAL_NUMBER && isfinite(v.data.number) && v.data.number >= 0 &&
      floor(v.data.number) == v.data.number &&
      v.data.number < TS_TIMER_U64_EXCLUSIVE_LIMIT) {
    *o = (uint64_t)v.data.number;
    return 0;
  }
  return -1;
}

static int val_id(toad_value_t v, int64_t *o) {
  uint64_t n = 0;
  if (val_u64(v, &n) || !n || n > (uint64_t)INT64_MAX) return -1;
  *o = (int64_t)n;
  return 0;
}

static tjob *find_locked(ts_timer_scheduler_t *s, int64_t id) {
  for (size_t i = 0; i < s->capacity; ++i) {
    if (s->jobs[i].id == id && s->jobs[i].state != T_EMPTY) return &s->jobs[i];
  }
  return NULL;
}

static void inactive_locked(ts_timer_scheduler_t *s, tjob *j) {
  if (j->active) {
    j->active = 0;
    if (s->active_count) s->active_count--;
  }
}

static int is_cancelled(tjob *j) {
  int r;
  sync_mutex_lock(&j->s->mutex);
  r = j->cancelled;
  sync_mutex_unlock(&j->s->mutex);
  return r;
}

static int request_locked(tjob *j, coro_executor_await_t *wake_out, int *wake_flag) {
  *wake_flag = 0;
  if (!j || term(j->state) || j->cancelled) return SALTS_EALREADY;
  j->cancelled = 1;
  if (j->state != T_RESERVED) j->state = T_CANCELLING;
  if (j->await_active) {
    *wake_out = j->await;
    *wake_flag = 1;
  }
  return SALTS_OK;
}

static int request_by_id(ts_timer_scheduler_t *s, int64_t id) {
  coro_executor_await_t h = {0};
  int wake = 0;
  int rc;
  if (!s) return SALTS_EINVAL;
  sync_mutex_lock(&s->mutex);
  tjob *j = find_locked(s, id);
  rc = j ? request_locked(j, &h, &wake) : SALTS_EALREADY;
  sync_mutex_unlock(&s->mutex);
  if (wake) (void)coro_executor_await_complete(s->ctx->executor, h, SALTS_ECANCELED);
  return rc;
}

static int ts_timer_wait(tjob *j, uint32_t ms) {
  coro_executor_await_t h = {0};
  int status = 0;
  int rc = coro_executor_await_begin(&h);
  int stop;
  if (rc) return rc;

  sync_mutex_lock(&j->s->mutex);
  j->await = h;
  j->await_active = 1;
  j->state = j->cancelled ? T_CANCELLING : T_SCHEDULED;
  stop = j->cancelled;
  sync_mutex_unlock(&j->s->mutex);

  if (stop) (void)coro_executor_await_complete(j->s->ctx->executor, h, SALTS_ECANCELED);
  rc = coro_executor_await_for(h, ms ? ms : 1, &status);

  sync_mutex_lock(&j->s->mutex);
  j->await_active = 0;
  if (!term(j->state) && !j->cancelled) j->state = T_PENDING;
  stop = j->cancelled;
  sync_mutex_unlock(&j->s->mutex);

  return rc ? rc : (stop || status == SALTS_ECANCELED ? SALTS_ECANCELED : SALTS_OK);
}

static void mark_terminal(tjob *j, tstate state, const char *err) {
  sync_mutex_lock(&j->s->mutex);
  j->await_active = 0;
  j->state = state;
  if (err) cp(j->error, sizeof(j->error), err);
  sync_mutex_unlock(&j->s->mutex);
}

static void timer_run(coro_t *co, void *arg) {
  tjob *j = (tjob *)arg;
  toad_script_ctx_t *c;
  (void)co;
  if (!j || !j->s) return;
  c = j->s->ctx;

  for (;;) {
    int saved_aborted;
    toad_flow_t saved_flow;
    uint32_t saved_nodes;
    uint32_t saved_loops;
    uint32_t saved_recursion;
    char saved_error[sizeof(c->env.error_msg)];
    toad_value_t r;
    int callback_failed = 0;
    char err[TS_TIMER_ERROR_SIZE];

    if (is_cancelled(j) || j->s->closing ||
        atomic_load_explicit(&c->closing, memory_order_acquire)) {
      mark_terminal(j, T_CANCELLED, "timer was cancelled");
      return;
    }
    if (ts_timer_wait(j, (uint32_t)j->interval) != SALTS_OK) {
      mark_terminal(j, T_CANCELLED, "timer was cancelled");
      return;
    }

    sync_mutex_lock(&j->s->mutex);
    if (j->cancelled || j->s->closing ||
        atomic_load_explicit(&c->closing, memory_order_acquire)) {
      sync_mutex_unlock(&j->s->mutex);
      mark_terminal(j, T_CANCELLED, "timer was cancelled");
      return;
    }
    j->state = T_RUNNING;
    sync_mutex_unlock(&j->s->mutex);

    ts_env_lock(c);
    if (c->memory_exhausted) {
      ts_env_unlock(c);
      mark_terminal(j, T_FAILED, "memory policy: context is exhausted");
      return;
    }

    saved_aborted = c->env.aborted;
    saved_flow = c->env.flow;
    toad_value_t saved_exception = c->env.error_value;
    c->env.error_value = (toad_value_t){.type = TOAD_VAL_NULL};
    int saved_line = c->env.error_line, saved_column = c->env.error_column;
    int last_line = c->env.last_line, last_column = c->env.last_column;
    saved_nodes = c->env.curr_nodes;
    saved_loops = c->env.curr_loop_iterations;
    saved_recursion = c->env.curr_recursion;
    memcpy(saved_error, c->env.error_msg, sizeof(saved_error));

    c->env.aborted = 0;
    c->env.flow = toad_FLOW_NORMAL;
    c->env.curr_nodes = 0;
    c->env.curr_loop_iterations = 0;
    c->env.curr_recursion = 0;
    c->env.error_msg[0] = '\0';

    r = toad_call_function_value(j->callback, 0, NULL, &c->env);
    toad_value_destroy(&r);

    if (c->env.aborted || c->env.flow != toad_FLOW_NORMAL) {
      callback_failed = 1;
      cp(err, sizeof(err), c->env.error_msg[0] ? c->env.error_msg : "timer callback failed");
    }

    toad_value_destroy(&c->env.error_value);
    c->env.error_value = saved_exception;
    c->env.error_line = saved_line;
    c->env.error_column = saved_column;
    c->env.last_line = last_line;
    c->env.last_column = last_column;
    toad_env_sweep_closures(&c->env);

    if (!callback_failed) {
      size_t env_bytes = toad_context_retained_bytes(&c->env);
      if (env_bytes == SIZE_MAX || env_bytes > c->memory_policy.max_context_bytes) {
        c->memory_exhausted = 1;
        callback_failed = 1;
        cp(err, sizeof(err), "memory policy: context quota exceeded");
      }
    }

    c->env.aborted = saved_aborted;
    c->env.flow = saved_flow;
    c->env.curr_nodes = saved_nodes;
    c->env.curr_loop_iterations = saved_loops;
    c->env.curr_recursion = saved_recursion;
    memcpy(c->env.error_msg, saved_error, sizeof(saved_error));
    ts_env_unlock(c);

    if (callback_failed) {
      mark_terminal(j, T_FAILED, err);
      return;
    }

    if (j->kind == T_AFTER) {
      mark_terminal(j, T_COMPLETED, NULL);
      return;
    }
  }
}

static void timer_cancel(void *arg, int status) {
  tjob *j = (tjob *)arg;
  (void)status;
  if (j) mark_terminal(j, T_CANCELLED, "timer was cancelled");
}

static void timer_finalize(void *arg) {
  tjob *j = (tjob *)arg;
  if (!j || !j->s) return;
  dropcb(j);
  sync_mutex_lock(&j->s->mutex);
  j->in_flight = 0;
  inactive_locked(j->s, j);
  sync_mutex_unlock(&j->s->mutex);
}

static int start(toad_script_ctx_t *c, tkind kind, uint64_t interval, toad_value_t cb,
                 int64_t *out) {
  ts_timer_scheduler_t *s = c ? c->timer_scheduler : NULL;
  tjob *j = NULL;
  coro_executor_task_t t;
  int rc;

  if (!s || !c->executor) {
    failctx(c, TOAD_SCRIPT_ERROR_STATE, "timer: executor is unavailable");
    return -1;
  }
  if (cb.data.function.closure_env) {
    toad_env_t *r = cb.data.function.closure_env;
    while (r->parent && r->parent != &c->env) r = r->parent;
    if (r != &c->env && !r->parent) r->parent = &c->env;
  }

  sync_mutex_lock(&s->mutex);
  if (s->closing || atomic_load_explicit(&c->closing, memory_order_acquire)) {
    sync_mutex_unlock(&s->mutex);
    failctx(c, TOAD_SCRIPT_ERROR_STATE, "timer: context is closing");
    return -1;
  }
  for (size_t i = 0; i < s->capacity; ++i) {
    if (term(s->jobs[i].state) && !s->jobs[i].in_flight) {
      j = &s->jobs[i];
      break;
    }
  }
  if (!j) {
    sync_mutex_unlock(&s->mutex);
    failctx(c, TOAD_SCRIPT_ERROR_STATE, "timer: job capacity exhausted");
    return -1;
  }

  memset(j, 0, sizeof(*j));
  j->s = s;
  if (s->next_id == INT64_MAX) s->next_id = 0;
  j->id = ++s->next_id;
  if (j->id <= 0) j->id = s->next_id = 1;
  j->kind = kind;
  j->interval = interval;
  j->callback = cb;
  keepcb(j);
  j->active = 1;
  j->in_flight = 1;
  j->state = T_SCHEDULED;
  s->active_count++;
  *out = j->id;
  sync_mutex_unlock(&s->mutex);

  t = (coro_executor_task_t){timer_run, timer_cancel, timer_finalize, j};
  rc = coro_executor_try_submit_to(c->executor, 0, &t);
  if (rc == SALTS_OK) return 0;

  dropcb(j);
  sync_mutex_lock(&s->mutex);
  j->in_flight = 0;
  inactive_locked(s, j);
  j->state = T_FAILED;
  cp(j->error, sizeof(j->error), "timer: executor rejected callback");
  sync_mutex_unlock(&s->mutex);

  failctx(c, rc == SALTS_ENOMEM ? TOAD_SCRIPT_ERROR_OOM : TOAD_SCRIPT_ERROR_STATE,
          "timer: executor queue is full");
  return -1;
}

static toad_value_t after(size_t n, toad_value_t *a, toad_env_t *e, void *d) {
  toad_script_ctx_t *c = (toad_script_ctx_t *)d;
  uint64_t ms = 0;
  int64_t id = 0;
  (void)e;
  if (n != 2 || val_u64(a[0], &ms) || ms > TS_TIMER_MAX_DELAY_MS ||
      a[1].type != TOAD_VAL_FUNCTION) {
    failctx(c, TOAD_SCRIPT_ERROR_ARGUMENT,
            "timer.after: expected (integer milliseconds, function)");
    return toad_val_num(0);
  }
  return start(c, T_AFTER, ms, a[1], &id) ? toad_val_num(0) : toad_val_int(id);
}

static toad_value_t every(size_t n, toad_value_t *a, toad_env_t *e, void *d) {
  toad_script_ctx_t *c = (toad_script_ctx_t *)d;
  uint64_t ms = 0;
  int64_t id = 0;
  (void)e;
  if (n != 2 || val_u64(a[0], &ms) || !ms || ms > TS_TIMER_MAX_DELAY_MS ||
      a[1].type != TOAD_VAL_FUNCTION) {
    failctx(c, TOAD_SCRIPT_ERROR_ARGUMENT,
            "timer.every: expected (positive integer milliseconds, function)");
    return toad_val_num(0);
  }
  return start(c, T_EVERY, ms, a[1], &id) ? toad_val_num(0) : toad_val_int(id);
}

static toad_value_t cancel(size_t n, toad_value_t *a, toad_env_t *e, void *d) {
  toad_script_ctx_t *c = (toad_script_ctx_t *)d;
  int64_t id = 0;
  (void)e;
  if (n != 1 || val_id(a[0], &id)) {
    failctx(c, TOAD_SCRIPT_ERROR_ARGUMENT, "timer.cancel: expected a positive timer id");
    return toad_val_num(0);
  }
  return toad_val_bool(request_by_id(c->timer_scheduler, id) == SALTS_OK);
}

static toad_value_t status(size_t n, toad_value_t *a, toad_env_t *e, void *d) {
  toad_script_ctx_t *c = (toad_script_ctx_t *)d;
  int64_t id = 0;
  const char *r = "invalid";
  (void)e;
  if (n != 1 || val_id(a[0], &id)) {
    failctx(c, TOAD_SCRIPT_ERROR_ARGUMENT, "timer.status: expected a positive timer id");
    return toad_val_num(0);
  }
  sync_mutex_lock(&c->timer_scheduler->mutex);
  tjob *j = find_locked(c->timer_scheduler, id);
  if (j) r = state_name(j->state);
  sync_mutex_unlock(&c->timer_scheduler->mutex);
  return toad_val_str(vstr_from_cstr(r));
}

int ts_timer_scheduler_init(toad_script_ctx_t *c, size_t cap) {
  ts_timer_scheduler_t *s;
  if (!c || !cap || cap > TS_TIMER_MAX_CAPACITY) return -1;
  s = (ts_timer_scheduler_t *)calloc(1, sizeof(*s));
  if (!s) return -1;
  s->jobs = (tjob *)calloc(cap, sizeof(*s->jobs));
  if (!s->jobs) {
    free(s);
    return -1;
  }
  s->ctx = c;
  s->capacity = cap;
  sync_mutex_init(&s->mutex);
  for (size_t i = 0; i < cap; ++i) s->jobs[i].s = s;
  c->timer_scheduler = s;
  return 0;
}

void ts_timer_scheduler_shutdown(toad_script_ctx_t *c) {
  ts_timer_scheduler_t *s;
  if (!c || !c->timer_scheduler) return;
  s = c->timer_scheduler;
  sync_mutex_lock(&s->mutex);
  s->closing = 1;
  for (size_t i = 0; i < s->capacity; ++i) {
    coro_executor_await_t h = {0};
    int wake = 0;
    (void)request_locked(&s->jobs[i], &h, &wake);
    if (wake) {
      sync_mutex_unlock(&s->mutex);
      (void)coro_executor_await_complete(c->executor, h, SALTS_ECANCELED);
      sync_mutex_lock(&s->mutex);
    }
  }
  sync_mutex_unlock(&s->mutex);
}

void ts_timer_scheduler_destroy(toad_script_ctx_t *c) {
  ts_timer_scheduler_t *s;
  if (!c || !c->timer_scheduler) return;
  s = c->timer_scheduler;
  for (size_t i = 0; i < s->capacity; ++i) dropcb(&s->jobs[i]);
  sync_mutex_destroy(&s->mutex);
  free(s->jobs);
  free(s);
  c->timer_scheduler = NULL;
}

void ts_timer_register_functions(toad_script_ctx_t *c) {
  toad_env_register_func(&c->env, "timer.after", after, c);
  toad_env_register_func(&c->env, "timer.every", every, c);
  toad_env_register_func(&c->env, "timer.cancel", cancel, c);
  toad_env_register_func(&c->env, "timer.status", status, c);
}

int toad_script_set_timer_capacity(toad_script_ctx_t *c, size_t cap) {
  ts_timer_scheduler_t *s;
  tjob *new_jobs;
  tjob *old_jobs;
  size_t old_capacity;

  if (!c || !c->timer_scheduler || !cap || cap > TS_TIMER_MAX_CAPACITY) return -1;
  if (ts_executor_ensure_capacity(c, cap) != 0) return -1;
  new_jobs = (tjob *)calloc(cap, sizeof(*new_jobs));
  if (!new_jobs) return -1;
  s = c->timer_scheduler;
  for (size_t i = 0; i < cap; ++i) new_jobs[i].s = s;

  sync_mutex_lock(&s->mutex);
  if (s->closing || s->active_count != 0) {
    sync_mutex_unlock(&s->mutex);
    free(new_jobs);
    return -1;
  }
  for (size_t i = 0; i < s->capacity; ++i) {
    if (s->jobs[i].in_flight) {
      sync_mutex_unlock(&s->mutex);
      free(new_jobs);
      return -1;
    }
  }
  old_jobs = s->jobs;
  old_capacity = s->capacity;
  s->jobs = new_jobs;
  s->capacity = cap;
  sync_mutex_unlock(&s->mutex);

  for (size_t i = 0; i < old_capacity; ++i) dropcb(&old_jobs[i]);
  free(old_jobs);
  return 0;
}

size_t ts_timer_scheduler_capacity(toad_script_ctx_t *c) {
  return c && c->timer_scheduler ? c->timer_scheduler->capacity : 0;
}

size_t toad_script_timer_active_count(toad_script_ctx_t *c) {
  ts_timer_scheduler_t *s;
  size_t n;
  if (!c || !c->timer_scheduler) return 0;
  s = c->timer_scheduler;
  sync_mutex_lock(&s->mutex);
  n = s->active_count;
  sync_mutex_unlock(&s->mutex);
  return n;
}

size_t toad_script_timer_failed_count(toad_script_ctx_t *c) {
  size_t n = 0;
  ts_timer_scheduler_t *s;
  if (!c || !c->timer_scheduler) return 0;
  s = c->timer_scheduler;
  sync_mutex_lock(&s->mutex);
  for (size_t i = 0; i < s->capacity; ++i) n += s->jobs[i].state == T_FAILED;
  sync_mutex_unlock(&s->mutex);
  return n;
}
