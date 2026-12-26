#include "event_loop.h"
#include "core/clock.h"
#include "threads/threads.h"
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

struct ts_event_loop_s {
  toad_script_ctx_t *ctx;
  sync_mutex_t mutex;
  sync_cond_t wake;

  ts_loop_ready_t *ready_head;
  ts_loop_ready_t *ready_tail;

  ts_loop_deadline_t **heap;
  size_t heap_count;
  size_t heap_capacity;
  uint64_t next_seq;

  sync_thread_t thread;
  int thread_started;
  int closing;
  _Atomic(const void *) worker_token;
};

static int deadline_less(const ts_loop_deadline_t *a, const ts_loop_deadline_t *b) {
  if (a->deadline_ms != b->deadline_ms) return a->deadline_ms < b->deadline_ms;
  return a->seq < b->seq;
}

static void heap_swap(ts_event_loop_t *loop, size_t i, size_t j) {
  ts_loop_deadline_t *tmp = loop->heap[i];
  loop->heap[i] = loop->heap[j];
  loop->heap[j] = tmp;
  loop->heap[i]->heap_index = i;
  loop->heap[j]->heap_index = j;
}

static void heap_sift_up(ts_event_loop_t *loop, size_t idx) {
  while (idx > 0) {
    size_t parent = (idx - 1u) / 2u;
    if (!deadline_less(loop->heap[idx], loop->heap[parent])) break;
    heap_swap(loop, idx, parent);
    idx = parent;
  }
}

static void heap_sift_down(ts_event_loop_t *loop, size_t idx) {
  for (;;) {
    size_t left = idx * 2u + 1u;
    size_t right = left + 1u;
    size_t smallest = idx;
    if (left < loop->heap_count && deadline_less(loop->heap[left], loop->heap[smallest]))
      smallest = left;
    if (right < loop->heap_count && deadline_less(loop->heap[right], loop->heap[smallest]))
      smallest = right;
    if (smallest == idx) break;
    heap_swap(loop, idx, smallest);
    idx = smallest;
  }
}

static int heap_push_locked(ts_event_loop_t *loop, ts_loop_deadline_t *node) {
  if (loop->heap_count == loop->heap_capacity) {
    size_t new_cap = loop->heap_capacity ? loop->heap_capacity * 2u : 16u;
    if (new_cap < loop->heap_capacity || new_cap > SIZE_MAX / sizeof(*loop->heap)) return -1;
    ts_loop_deadline_t **grown =
        (ts_loop_deadline_t **)realloc(loop->heap, new_cap * sizeof(*loop->heap));
    if (!grown) return -1;
    loop->heap = grown;
    loop->heap_capacity = new_cap;
  }
  size_t idx = loop->heap_count++;
  loop->heap[idx] = node;
  node->heap_index = idx;
  heap_sift_up(loop, idx);
  return 0;
}

static void heap_remove_locked(ts_event_loop_t *loop, size_t idx) {
  ts_loop_deadline_t *removed = loop->heap[idx];
  size_t last = --loop->heap_count;
  removed->heap_index = SIZE_MAX;
  if (idx < last) {
    loop->heap[idx] = loop->heap[last];
    loop->heap[idx]->heap_index = idx;
    heap_sift_up(loop, idx);
    heap_sift_down(loop, loop->heap[idx]->heap_index);
  }
}

static void loop_worker_main(void *arg) {
  ts_event_loop_t *loop = (ts_event_loop_t *)arg;
  atomic_store_explicit(&loop->worker_token, sync_thread_current_token(), memory_order_release);

  for (;;) {
    ts_loop_cb_fn cb = NULL;
    void *cb_arg = NULL;

    sync_mutex_lock(&loop->mutex);
    for (;;) {
      /* 1. Fire any expired deadlines first (in deadline/FIFO order). */
      if (loop->heap_count > 0) {
        uint64_t now = monotonic_ms();
        ts_loop_deadline_t *top = loop->heap[0];
        if (top->deadline_ms <= now) {
          heap_remove_locked(loop, 0);
          cb = top->cb;
          cb_arg = top->arg;
          break;
        }
      }

      /* 2. Pop next ready callback in FIFO order. */
      if (loop->ready_head) {
        ts_loop_ready_t *node = loop->ready_head;
        loop->ready_head = node->next;
        if (!loop->ready_head) loop->ready_tail = NULL;
        node->next = NULL;
        node->queued = 0;
        cb = node->cb;
        cb_arg = node->arg;
        break;
      }

      /* 3. Exit once closing and both queues are empty. */
      if (loop->closing && loop->heap_count == 0) {
        sync_mutex_unlock(&loop->mutex);
        atomic_store_explicit(&loop->worker_token, NULL, memory_order_release);
        return;
      }

      /* 4. Sleep until next deadline or wakeup signal. */
      if (loop->heap_count > 0) {
        uint64_t now = monotonic_ms();
        uint64_t target = loop->heap[0]->deadline_ms;
        if (target <= now) continue;
        uint64_t diff_ms = target - now;
        uint64_t timeout_ns =
            diff_ms > UINT64_MAX / UINT64_C(1000000) ? UINT64_MAX : diff_ms * UINT64_C(1000000);
        (void)sync_cond_timedwait(&loop->wake, &loop->mutex, timeout_ns);
      } else {
        sync_cond_wait(&loop->wake, &loop->mutex);
      }
    }
    sync_mutex_unlock(&loop->mutex);

    if (cb) cb(cb_arg);
  }
}

static int ensure_worker_started_locked(ts_event_loop_t *loop) {
  if (loop->thread_started) return 0;
  if (sync_thread_create(&loop->thread, loop_worker_main, loop) != 0) return -1;
  loop->thread_started = 1;
  return 0;
}

ts_event_loop_t *ts_event_loop_create(toad_script_ctx_t *ctx) {
  ts_event_loop_t *loop = (ts_event_loop_t *)calloc(1, sizeof(*loop));
  if (!loop) return NULL;
  loop->ctx = ctx;
  sync_mutex_init(&loop->mutex);
  sync_cond_init(&loop->wake);
  atomic_init(&loop->worker_token, NULL);
  return loop;
}

void ts_event_loop_shutdown_and_join(ts_event_loop_t *loop) {
  if (!loop) return;
  int join_needed = 0;
  sync_mutex_lock(&loop->mutex);
  loop->closing = 1;
  join_needed = loop->thread_started;
  sync_cond_broadcast(&loop->wake);
  sync_mutex_unlock(&loop->mutex);

  if (join_needed) {
    (void)sync_thread_join(&loop->thread);
    sync_thread_destroy(&loop->thread);
    sync_mutex_lock(&loop->mutex);
    loop->thread_started = 0;
    sync_mutex_unlock(&loop->mutex);
  }
}

void ts_event_loop_destroy(ts_event_loop_t *loop) {
  if (!loop) return;
  ts_event_loop_shutdown_and_join(loop);
  free(loop->heap);
  sync_cond_destroy(&loop->wake);
  sync_mutex_destroy(&loop->mutex);
  free(loop);
}

int ts_event_loop_is_current(const ts_event_loop_t *loop) {
  if (!loop) return 0;
  const void *tok = atomic_load_explicit(&loop->worker_token, memory_order_acquire);
  return tok != NULL && tok == sync_thread_current_token();
}

int ts_event_loop_post_ready(ts_event_loop_t *loop, ts_loop_ready_t *node,
                             ts_loop_cb_fn cb, void *arg) {
  if (!loop || !node || !cb) return -1;
  sync_mutex_lock(&loop->mutex);
  if (loop->closing && !loop->thread_started) {
    sync_mutex_unlock(&loop->mutex);
    return -1;
  }
  if (ensure_worker_started_locked(loop) != 0) {
    sync_mutex_unlock(&loop->mutex);
    return -1;
  }
  if (!node->queued) {
    node->cb = cb;
    node->arg = arg;
    node->next = NULL;
    node->queued = 1;
    if (loop->ready_tail) loop->ready_tail->next = node;
    else loop->ready_head = node;
    loop->ready_tail = node;
    sync_cond_signal(&loop->wake);
  }
  sync_mutex_unlock(&loop->mutex);
  return 0;
}

int ts_event_loop_schedule_deadline(ts_event_loop_t *loop, ts_loop_deadline_t *node,
                                    uint64_t delay_ms, ts_loop_cb_fn cb, void *arg) {
  if (!loop || !node || !cb) return -1;
  uint64_t now = monotonic_ms();
  if (delay_ms > UINT64_MAX - now) return -1;
  uint64_t target = now + delay_ms;

  sync_mutex_lock(&loop->mutex);
  if (loop->closing) {
    sync_mutex_unlock(&loop->mutex);
    return -1;
  }
  if (ensure_worker_started_locked(loop) != 0) {
    sync_mutex_unlock(&loop->mutex);
    return -1;
  }
  if (node->heap_index != SIZE_MAX) {
    heap_remove_locked(loop, node->heap_index);
  }
  node->deadline_ms = target;
  node->seq = ++loop->next_seq;
  node->cb = cb;
  node->arg = arg;
  if (heap_push_locked(loop, node) != 0) {
    sync_mutex_unlock(&loop->mutex);
    return -1;
  }
  if (node->heap_index == 0) sync_cond_signal(&loop->wake);
  sync_mutex_unlock(&loop->mutex);
  return 0;
}

int ts_event_loop_cancel_deadline(ts_event_loop_t *loop, ts_loop_deadline_t *node) {
  if (!loop || !node) return 0;
  int removed = 0;
  sync_mutex_lock(&loop->mutex);
  if (node->heap_index != SIZE_MAX && node->heap_index < loop->heap_count &&
      loop->heap[node->heap_index] == node) {
    heap_remove_locked(loop, node->heap_index);
    removed = 1;
    sync_cond_signal(&loop->wake);
  }
  sync_mutex_unlock(&loop->mutex);
  return removed;
}
