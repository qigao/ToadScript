#ifndef TOAD_SCRIPT_EVENT_LOOP_H
#define TOAD_SCRIPT_EVENT_LOOP_H

#include <stddef.h>
#include <stdint.h>

typedef struct toad_script_ctx_s toad_script_ctx_t;
typedef struct ts_event_loop_s ts_event_loop_t;

typedef void (*ts_loop_cb_fn)(void *arg);

typedef struct ts_loop_ready_s {
  struct ts_loop_ready_s *next;
  ts_loop_cb_fn cb;
  void *arg;
  uint8_t queued;
} ts_loop_ready_t;

typedef struct ts_loop_deadline_s {
  uint64_t deadline_ms;
  uint64_t seq;
  ts_loop_cb_fn cb;
  void *arg;
  size_t heap_index; /* SIZE_MAX when not scheduled */
} ts_loop_deadline_t;

/* Allocates loop metadata without starting a background thread (lazy start). */
ts_event_loop_t *ts_event_loop_create(toad_script_ctx_t *ctx);

/* Closes admission, wakes and joins the background thread if started, and drains
 * any remaining ready callbacks before returning. */
void ts_event_loop_shutdown_and_join(ts_event_loop_t *loop);

/* Frees loop storage after shutdown_and_join has completed. */
void ts_event_loop_destroy(ts_event_loop_t *loop);

/* Returns nonzero when called on this loop's background worker thread. */
int ts_event_loop_is_current(const ts_event_loop_t *loop);

/* Enqueues an intrusive ready node (FIFO). Lazily starts the worker thread
 * when needed. Returns 0 on success, -1 if closing or thread start failed. */
int ts_event_loop_post_ready(ts_event_loop_t *loop, ts_loop_ready_t *node,
                             ts_loop_cb_fn cb, void *arg);

/* Schedules an intrusive deadline node in O(log N) after delay_ms. Lazily
 * starts the worker thread when needed. Returns 0 on success, -1 on error. */
int ts_event_loop_schedule_deadline(ts_event_loop_t *loop, ts_loop_deadline_t *node,
                                    uint64_t delay_ms, ts_loop_cb_fn cb, void *arg);

/* Removes a pending deadline node in O(log N). Returns 1 if cancelled before
 * firing, 0 if it was not scheduled or already popped for execution. */
int ts_event_loop_cancel_deadline(ts_event_loop_t *loop, ts_loop_deadline_t *node);

/* Initializes an intrusive deadline node to the unscheduled sentinel state. */
static inline void ts_loop_deadline_init(ts_loop_deadline_t *node) {
  if (!node) return;
  node->deadline_ms = 0;
  node->seq = 0;
  node->cb = NULL;
  node->arg = NULL;
  node->heap_index = SIZE_MAX;
}

static inline void ts_loop_ready_init(ts_loop_ready_t *node) {
  if (!node) return;
  node->next = NULL;
  node->cb = NULL;
  node->arg = NULL;
  node->queued = 0;
}

#endif /* TOAD_SCRIPT_EVENT_LOOP_H */
