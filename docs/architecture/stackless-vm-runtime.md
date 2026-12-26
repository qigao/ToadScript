# Stackless VM Runtime & Event Loop Architecture (Removing `coro_executor` / `minicoro`)

## 1. Background & Evidence

Toad currently uses two separate concurrency mechanisms across `engine/` and `script/`:

1. **Heap-allocated AST continuations (`engine/src/generator.c`)**: `function*` and `async function*` never capture a native C stack. Each frame stores explicit syntax continuations and operands so cycle GC, context memory quotas, and passive discard work deterministically.
2. **Stackful `minicoro` executor (`script/src/script.c`, `task.c`, `timer.c`, `worker_mod.c`)**: Every non-worker `toad_script_ctx_t` eagerly spawns a single-shard `salts-base` `coro_executor_t` backed by `vendor/minicoro`.

Auditing the actual repository and `salts-base` implementation surfaced four structural problems with retaining stackful coroutines:

- **`[HIGH]` Large unguarded heap stacks (`~130 KiB` RSS per coroutine)**: `salts-base/core/module.json` does not enable `MCO_USE_VMEM_ALLOCATOR`. `coro.c` commits `128 KiB` stack + `1 KiB` storage via `calloc()` with no OS guard page. Toad defaults to `max_capacity = 128` (`script/src/script.c:1192`, scaling up to `1024` at `script/src/script.c:119`), retaining up to **16.5–132 MiB RSS per context** in a pool that never shrinks. Combining a `128 KiB` unguarded stack with `vm_run_engine_inner`'s `~20 KiB` C stack frame risks silent heap corruption under mixed VM/AST recursion.
- **`[HIGH]` Pool saturation & starvation deadlock**: `coro_executor_worker` caps active coroutines at `max_capacity`. If 128 tasks await a 129th task still queued behind the pool cap, the executor deadlocks.
- **`[HIGH]` No real non-blocking C I/O uses `coro_executor`**: Full-repo inspection confirms `engine/` and `modules/*` never call `coro_executor`. In `modules/net/src/mod_http.c`, `http.get`, `http.post`, and `ws.*` invoke synchronous `CHttp` calls while holding `ctx->env_mutex`, blocking the sole executor shard until completion or timeout (`docs/advanced/tasks.md`). Meanwhile, HTTP server deployments already isolate request business logic outside `coro_executor`, paying an idle OS thread and stack pool per context for zero benefit.
- **`[MED]` GC, cancellation, and WebAssembly friction**: Force-destroying a suspended `minicoro` stack (`coro_scheduler_destroy`) skips local C cleanup; GC cannot scan C stacks; and `minicoro.h` requires Emscripten `-s ASYNCIFY=1` (1.5–2× code size, 20–50% runtime overhead) and does not work on WASI SDK.

---

## 2. Options Considered & Decision

| Option | Summary | Tradeoff | Decision |
| --- | --- | --- | --- |
| **A. Keep stackful `minicoro`** | Keep `coro_executor` for tasks/timers/async; optionally add vmem guard pages | Still retains 128-slot stack pool, blocks WASI, forces Asyncify on WASM, and cannot unify with GC-tracked generators | Rejected |
| **B. Hybrid + lazy `coro_executor`** | Stackless VM for `function*`/`async`, keep lazy `coro_executor` only for legacy `task.spawn` implicit `task.sleep/yield/join` | Preserves legacy non-`await` `task.sleep()` inside arbitrary sync helpers, but maintains two schedulers and keeps `minicoro` dependency | Rejected |
| **C. Fully stackless VM + lightweight event loop (Pure TS/JS async)** | Remove `coro_executor`/`minicoro` completely; `task.sleep`/`task.yield`/`task.join` return `Promise` (`AsyncHandle`) requiring `await`; unify generators, `async`, `Promise`, timers, and worker waits on stackless frames + one lightweight event loop | **Breaking script API change** for `task.sleep`/`task.yield`/`task.join` (~35 test/example sites to migrate); eliminates all native stack switching, unlocks ~256B coroutines, 0 idle threads for HTTP server contexts, and native WASM/WASI compatibility | **Selected** |

---

## 3. Target Architecture

```mermaid
flowchart TD
    Host["Host / HTTP Server Thread (toad_script_run / exec)"] -->|sync script: 0 bg threads| Eval["Engine Eval + Micro-VM (heap-reused reg/call stack)"]
    Host -->|top-level await| Pump["Inline Microtask Drain / Event Loop Wait"]

    subgraph Engine["toad_engine (Stackless Coroutine Core, Zero OS/Coro Deps)"]
        VMCoro["toad_vm_coro_t (32-bit bytecode, YIELD/AWAIT, ~128-512B)"]
        ASTCoro["generator_t AST Fallback (SYNC / ASYNC_GEN / ASYNC_FN)"]
    end

    subgraph Script["toad_script (Lightweight Event Loop, No minicoro)"]
        Loop["ts_event_loop_t (lazy-started: FIFO ready_queue + min-heap)"]
        TaskReg["ts_task_scheduler_t (AsyncHandle / Promise / task.spawn)"]
        TimerReg["ts_timer_scheduler_t (deadline_heap entries, ~80B each)"]
        WorkerPool["ts_worker_pool_t (OS worker threads)"]
    end

    Eval --> VMCoro
    Eval --> ASTCoro
    VMCoro -->|"SUSPENDED_AWAIT(handle)"| TaskReg
    ASTCoro -->|"SUSPENDED_AWAIT(handle)"| TaskReg
    TaskReg --> Loop
    TimerReg --> Loop
    WorkerPool -->|"complete -> push ready + cond_signal"| Loop
    Loop -->|"resume step (serialized under env_mutex)"| VMCoro
    Loop -->|"resume step (serialized under env_mutex)"| ASTCoro
```

### Module Ownership Boundaries

- **`engine/` (pure C11, zero threads, zero `coro_executor`)**:
  - Owns `toad_vm_exec_stack_t` (reusable heap register/call stack attached to root `toad_env_t`, removing the `~20 KiB` stack buffer from `vm_run_engine_inner`).
  - Owns stackless coroutine execution for both **VM fast path** (`toad_vm_coro_t`) and **AST fallback** (`generator_t`), sharing one public `toad_coroutine_t` handle and GC/memory accounting interface.
  - Exposes a single synchronous step API (`toad_coro_step`) that returns one of four outcomes: `YIELDED(val)`, `AWAITING(handle)`, `COMPLETED(val)`, or `THREW(err)`.
- **`script/` (event loop & host integration, zero `coro_executor` / `minicoro`)**:
  - Replaces `ctx->executor` (`coro_executor_t`) with `ctx->event_loop` (`ts_event_loop_t`), **lazily started** on first async/timer/task submission (or driven externally in single-threaded / WASM builds via `toad_script_pump_events()`).
  - Drives `Promise`, `async function`, `async function*`, `task.spawn`, `task.sleep`, `task.yield`, `task.join`, `timer.after`, `timer.every`, and `worker` completions through one unified subscription + ready-queue + deadline-heap protocol.
- **`modules/net/`**:
  - Unchanged in Stages 1–3 (remains synchronous `CHttp` under existing contract); Stage 4 (optional follow-up) can submit `CHttp` work to an async I/O pool and return an `AsyncHandle` (`Promise`) that resolves into `ts_event_loop_t` without ever blocking `env_mutex`.

---

## 4. Core Data Structures & Memory Layouts

### 4.1 Zero Public ABI v4 Breakage

- `sizeof(toad_value_t) == 48` (`TOAD_SCRIPT_NATIVE_ABI_VERSION == 4`) and `sizeof(toad_reg_t) == 16` remain **unchanged**.
- `toad_coroutine_t` remains opaque to external hosts (created/stepped/released through existing `toad_coroutine_*` / `toad_generator_*` APIs).

### 4.2 Heap-Reused VM Execution Stack (Removes 20 KiB C Stack Frame)

```c
/* Owned by root toad_env_t (lazily allocated on first VM entry, freed in toad_env_free). */
typedef struct toad_vm_scratch_s {
    toad_reg_t regs[TOAD_VM_STACK_REGS];         /* 512 * 16B = 8 KiB */
    vm_call_info_t calls[TOAD_VM_MAX_CALL_DEPTH]; /* 128 * 24B = 3 KiB */
    toad_var_entry_t *ext_slots[TOAD_VM_MAX_EXT];
    toad_reg_t init_vals[TOAD_VM_MAX_EXT];
    uint8_t in_use;                              /* Reentrant calls allocate a child scratch */
} toad_vm_scratch_t;
```

- Steady-state non-reentrant VM calls take `root_env->vm_scratch` with `0` heap allocations and reduce `vm_run_engine_inner` C stack usage from `~20 KiB` to `< 1 KiB`.
- Reentrant VM invocations (e.g., VM -> native callback -> VM) check `in_use` and allocate/free a temporary `toad_vm_scratch_t` on the heap (still zero C-stack bloat).

### 4.3 Unified Stackless Coroutine Protocol (`engine/src/generator.c` + `engine/src/vm/`)

#### Step Result Enum (Internal Engine Contract)

```c
typedef enum {
    TOAD_STEP_DONE = 0,       /* Returned normally; *out holds return value */
    TOAD_STEP_YIELDED = 1,    /* Suspended at yield; *out holds yielded value */
    TOAD_STEP_AWAITING = 2,   /* Suspended at await; *out holds AsyncHandle / WorkerHandle */
    TOAD_STEP_ERROR = -1      /* Aborted or threw; env->flow / env->error_value populated */
} toad_step_status_t;
```

#### AST Stackless Async Functions (`TOAD_GEN_KIND_ASYNC_FN`)

Currently `recursive_parser.c:2159` lowers `async function f(args) { body }` into a wrapper calling `__toad_async_submit(() => { body })`. Under the stackless model:

- `generator_t` gains `uint8_t kind`:
  - `TOAD_GEN_SYNC` (`function*`)
  - `TOAD_GEN_ASYNC_GEN` (`async function*`)
  - `TOAD_GEN_ASYNC_FN` (`async function` and `task.spawn` async bodies)
- In `TOAD_GEN_ASYNC_FN` and `TOAD_GEN_ASYNC_GEN`, evaluating `await expr` (or `for await` / `yield*` over an async iterator):
  1. Evaluates `expr` to `val`.
  2. If `val` is **not** an `AsyncHandle` or `WorkerHandle`, `await` evaluates immediately to `val` without suspending (fast path).
  3. If `val` **is** a handle, `eval_await_fast_probe(val, env, &settled_val, &is_settled)` asks the host hook whether the handle is already terminally settled (optional zero-suspend fast path for `Promise.resolve(x)`).
  4. If pending, the AST continuation saves its current frame/operand state (reusing `toad_generator_frame_t` / `toad_generator_expression_t`!) and returns `TOAD_STEP_AWAITING` with `*out = val` (**completely releasing the C stack**).
  5. When the awaited handle settles, the event loop resumes the coroutine via:
     - `TOAD_GEN_NEXT` with the resolved value, or
     - `TOAD_GEN_THROW` with the rejection reason (which naturally enters any enclosing `try { await p; } catch (e) { ... } finally { ... }` frame!).

#### Micro-VM Stackless Coroutine Frame (`toad_vm_coro_t`)

For scalar/OOP/vector `function*` and `async function` bodies accepted by `vm_compile.c`:

```c
typedef struct {
    uint32_t start_pc;   /* Inclusive */
    uint32_t end_pc;     /* Exclusive */
    uint32_t handler_pc; /* Entry PC of finally/catch cleanup block */
    uint8_t is_finally;
    uint8_t err_reg;     /* Destination register for caught error, or 0xFF */
    uint8_t pad[2];
} toad_vm_eh_entry_t;

typedef struct toad_vm_coro_s {
    toad_coroutine_t header;     /* Shared handle header (ref_count, state, env, body) */
    const toad_bc_chunk_t *chunk;
    uint32_t pc;                 /* Next instruction to execute on resume */
    uint8_t resume_dst_reg;      /* Register receiving next(v) / resolved await value */
    uint8_t kind;                /* TOAD_GEN_SYNC or TOAD_GEN_ASYNC_FN */
    uint8_t num_regs;
    uint8_t has_pending_ret;     /* Tracking return() unwinding through finally */
    toad_reg_t pending_ret;
    toad_reg_t regs[];           /* Flexible array: exact num_regs * 16B (typically 64-256B) */
} toad_vm_coro_t;
```

New Micro-VM opcodes (extending `vm_internal.h`):
- `VM_OP_YIELD A, B`: saves `pc`, sets `resume_dst_reg = A`, outputs `vm_reg_to_value(regs[B])`, returns `TOAD_STEP_YIELDED`.
- `VM_OP_AWAIT A, B` (and `VM_OP_AWAIT_CALL` for awaiting an async/builtin handle stored in an auxiliary handle register): saves `pc`, sets `resume_dst_reg = A`, outputs the handle, returns `TOAD_STEP_AWAITING`.
- `VM_OP_END_FINALLY`: resumes pending `return`/`throw` completion after executing a `finally` block.

Memory footprint comparison:
- `minicoro` stackful frame: `~131,072 B` (128 KiB fixed stack + 1 KiB storage + header).
- `toad_vm_coro_t` (8 registers): `sizeof(toad_vm_coro_t) + 8 * 16B ≈ 200 B` (**~650× smaller**).

### 4.4 Lightweight Event Loop (`script/src/event_loop.h`, `event_loop.c`)

Replaces `coro_executor_t` completely. Uses only standard SaltsBase `sync_mutex_t`, `sync_cond_t`, `monotonic_ms()`, and one optional OS thread (created lazily on first submission when `TOAD_SCRIPT_INIT_EXTERNAL_LOOP` is not set).

```c
typedef enum {
    TS_LOOP_ITEM_TASK = 1,
    TS_LOOP_ITEM_TIMER = 2
} ts_loop_item_kind_t;

typedef struct ts_loop_ready_node_s {
    struct ts_loop_ready_node_s *next;
    ts_loop_item_kind_t kind;
    void *item;
} ts_loop_ready_node_t;

typedef struct ts_loop_deadline_s {
    uint64_t deadline_ms;
    uint64_t seq;         /* Monotonic tie-breaker preserving FIFO for equal deadlines */
    ts_loop_item_kind_t kind;
    void *item;
    size_t heap_index;    /* O(log N) cancel/remove without linear scan */
} ts_loop_deadline_t;

typedef struct ts_event_loop_s {
    toad_script_ctx_t *ctx;
    sync_mutex_t mutex;
    sync_cond_t wake;
    /* FIFO ready queue (intrusive nodes owned by task/timer slots -> 0 malloc on enqueue) */
    ts_loop_ready_node_t *ready_head;
    ts_loop_ready_node_t *ready_tail;
    /* Binary min-heap of active sleep/timer deadlines (replaces O(N) await_slots scan) */
    ts_loop_deadline_t **heap;
    size_t heap_count;
    size_t heap_capacity;
    uint64_t next_seq;
    /* Lazy background worker thread */
    thread_t worker;
    int thread_started;
    int external_driven;  /* 1 for single-threaded / WASM host-pumped mode */
    int closing;
    atomic_int has_pending; /* Fast lock-free check on unlock/exit */
} ts_event_loop_t;
```

Key properties:
- **Zero idle cost for HTTP servers**: `toad_script_init()` initializes `ts_event_loop_t` metadata only (`thread_started = 0`). Synchronous `toad_script_run()` / `toad_script_exec()` scripts spawn **0 OS threads** and allocate **0 coroutine stacks**.
- **O(log N) timers & sleeps**: Cancelling a `timer.after` / `timer.every` / `task.sleep` removes its `ts_loop_deadline_t` in $O(\log N)$ using `heap_index` (replacing `coro_executor`'s $O(N)$ linear scan over `await_slots`).
- **Zero-allocation enqueue**: Every `ts_task_job_t` and `tjob` embeds its own `ts_loop_ready_node_t` and `ts_loop_deadline_t` inline inside the bounded registry slot.
- **No pool-cap deadlock**: Because suspended tasks hold only a small stackless frame (`~200B–2KB`) instead of a `128 KiB` stack, admission is bounded solely by the explicit `task_capacity` (up to 65,536) and `max_task_bytes` memory policy.

---

## 5. Lifecycle, State Transitions & Locking Protocol

### 5.1 Unified Task / Promise State Machine

```mermaid
stateDiagram-v2
    [*] --> RESERVED: admit slot under s->mutex
    RESERVED --> SCHEDULED: ready_queue push (async / task.spawn / yield)
    RESERVED --> DEFERRED: waiting on upstream Promise / timer / worker
    SCHEDULED --> RUNNING: event loop or host inline drain pops item
    RUNNING --> WAITING: TOAD_STEP_AWAITING(target_handle)
    WAITING --> SCHEDULED: target settles / timer fires / worker finishes / cancel
    DEFERRED --> SCHEDULED: upstream Promise group ready / cancel
    RUNNING --> COMPLETED: TOAD_STEP_DONE
    RUNNING --> FAILED: TOAD_STEP_ERROR / quota exceeded
    RUNNING --> CANCELLED: cancelled flag observed
    SCHEDULED --> CANCELLED: cancel before run
    DEFERRED --> CANCELLED: cancel before upstream settles
    COMPLETED --> RELEASING: consumed by await or task.release()
    FAILED --> RELEASING: consumed by await or task.release()
    CANCELLED --> RELEASING: consumed by await or task.release()
    RELEASING --> [*]
```

### 5.2 Lock Hierarchy (Deadlock-Free by Construction)

Strict global lock ordering across `script/`:
1. **`ctx->env_mutex`** (outermost, re-entrant): Protects all `toad_env_t` reads/writes, AST/VM execution, value cloning, and GC sweeps.
2. **`task_scheduler->mutex` / `timer_scheduler->mutex` / `worker_pool->mutex`** (middle, leaf-short critical sections): Protects slot states, subscription lists, and waiter pointers. Never held during script execution or value destruction.
3. **`event_loop->mutex`** (innermost, leaf): Protects `ready_head`/`ready_tail` and `deadline_heap`. Never acquires any other mutex.

**Critical Invariant**:
- When a host thread performs top-level `await p`:
  1. First, while holding `env_mutex`, it drains any `ready_queue` items inline (preserving Phase 5's single-thread microtask fast path: zero thread-context switch for `Promise.resolve().then(...)` chains).
  2. Only if `p` is still waiting on an external event (timer deadline or OS worker thread), the host thread calls `ts_env_suspend_unlock_no_flush(ctx)` and waits on `s->changed` until the background event-loop thread finishes `p` and broadcasts `s->changed`.
- A `ts_worker_pool_t` worker thread finishing a job acquires `worker_pool->mutex` -> resolves the waiting `ts_task_job_t` under `task_scheduler->mutex` -> pushes the resumed task onto `event_loop->ready_queue` under `event_loop->mutex` -> signals `event_loop->wake`. It never touches `env_mutex` or `toad_env_t`.

---

## 6. GC, Memory Quotas, Cancellation & WASM Compatibility

1. **Cycle GC & Retained Bytes**:
   - Every `toad_vm_coro_t` and `generator_t` is tracked in `root_env`'s existing generator list (`toad_env_track_generator`).
   - `toad_vm_coro_t` stores pure scalar `toad_reg_t` (no heap references inside `regs[]`; upvalue cells live in `g->env` which GC already traces), so `toad_generator_storage_bytes()` reports exact `sizeof(toad_vm_coro_t) + num_regs * sizeof(toad_reg_t)`.
   - Suspended tasks charge `task_job_bytes(j)` (including `toad_generator_storage_bytes`) against `ctx->memory_policy.max_task_bytes` on every step boundary.
2. **Cooperative Cancellation & Shutdown**:
   - `task.cancel(idOrHandle)` transitions a non-terminal job to `CANCELLING`:
     - If `WAITING` on a sleep deadline: removes deadline from `deadline_heap` in $O(\log N)$ and pushes the job onto `ready_queue` with `cancelled = 1`.
     - If `WAITING` on an upstream `AsyncHandle` / `WorkerHandle`: detaches waiter subscription and pushes the job onto `ready_queue` with `cancelled = 1`.
     - When resumed with `cancelled = 1`, the coroutine is closed (`TOAD_GEN_RETURN` / discard), releasing all frame values and rejecting downstream waiters cleanly — **no C stack ever left dangling**.
   - `toad_script_free(ctx)`:
     1. Rejects re-entrant calls from inside the event-loop thread (`TOAD_SCRIPT_ERROR_STATE`).
     2. Closes task & timer admission, cancels all active jobs/timers, and closes `worker_pool`.
     3. Wakes and joins the event-loop thread (if lazily started) after draining terminal cleanup.
     4. Destroys registries and frees `root_env->vm_scratch`.
3. **WASM / WASI Readiness**:
   - With `coro_executor` removed, `toad_engine` + `toad_script` core has **zero assembly context switching** and **zero Asyncify dependency**.
   - When compiled with `-DTOAD_SCRIPT_NO_THREADS` (or `__wasm__`), `ts_event_loop_t` sets `external_driven = 1`, never spawns a background thread, and exposes `toad_script_pump_events(ctx, now_ms, &next_deadline_ms)` so the JS/WASI host drives timers and Promise microtasks directly from `setTimeout` / `queueMicrotask`.

---

## 7. Public API & Breaking Script Semantics Changes

### 7.1 Breaking Script API Changes (Explicitly Authorized)

| Script API | Previous (Stackful) Semantics | New (Pure TS/JS Stackless) Semantics |
| --- | --- | --- |
| `task.sleep(ms)` | Synchronously suspended current `coro_executor` stack; returned `0`; only valid inside managed task | Returns `Promise<void>` (`AsyncHandle`) resolved after `ms` milliseconds (`0..UINT32_MAX-1`); **must be `await`ed**; valid anywhere (top-level, `async function`, `async function*`, `task.spawn`) |
| `task.yield()` | Synchronously yielded `coro_executor` slice; returned `0`; only valid inside managed task | Returns `Promise<void>` (`AsyncHandle`) scheduled at the tail of `ready_queue` (next microtask/event-loop turn); **must be `await`ed** |
| `task.join(id)` | Synchronously blocked current `coro_executor` stack until `id` settled; returned result | Returns `Promise<any>` (`AsyncHandle`) resolving to `id`'s result or rejecting with `id`'s error; **must be `await`ed** |
| `task.spawn(fn)` | Ran `fn` on a `minicoro` stack so nested sync helpers could implicitly sleep/yield | Submits `fn` to the task registry; if `fn` is `async` (or returns an `AsyncHandle`), the task adopts and tracks it to completion; plain sync functions run to completion without implicit mid-function suspension |
| `timer.after` / `timer.every` | Each timer held a `128 KiB` `minicoro` coroutine sleeping in `coro_executor_await_for` | Stored as an `~80B` node in `ts_event_loop_t.deadline_heap`; callback executes serialized under `env_mutex` on fire (100% API-compatible) |

### 7.2 Public C API Impact

- **Unchanged**: `toad_script_init`, `toad_script_free`, `toad_script_run`, `toad_script_compile`, `toad_script_exec`, `toad_script_set_task_capacity`, `toad_script_task_active_count`, `toad_script_task_failed_count`, `toad_script_timer_active_count`, `toad_script_get_memory_stats`, Host ABI v1, and Native Engine ABI v4 (`sizeof(toad_value_t) == 48`).
- **Removed internal dependency**: `script/src/` no longer includes `<coro/coro_executor.h>` or links `coro_executor`/`minicoro` runtime threads.
- **Migration scope in repository** (facts from full-repo audit):
  - `script/test/test_script_ast.c`: ~18 call sites (`task.yield()` -> `await task.yield()`, `task.sleep(...)` -> `await task.sleep(...)`).
  - `script/test/test_script_task.c`: ~12 call sites (`task.spawn(async () => { await task.sleep(...); })`, `await task.join(...)`).
  - `script/test/test_script_worker_pool.c`: ~3 call sites (`task.spawn(async () => { await task.yield(); ... })`).
  - `examples/`: `polymarket_patterns.toad` (`sleep_before_retry` & `execute_until` become `async`), `polymarket_multi_channel*.toad`, `task_parallel_http.toad`.
  - `docs/`: update `docs/advanced/tasks.md`, `docs/advanced/timers.md`, `docs/architecture/toad-executor-runtime.md`, and `docs/ARCHITECTURE.md`.

---

## 8. Phased Implementation & Verification Plan

| Stage | Scope | Files Touched | Verification Gate |
| --- | --- | --- | --- |
| **S1: VM Heap Scratch + `TOAD_GEN_KIND_ASYNC_FN`** | Move `vm_run_engine_inner` `~20 KiB` stack arrays to root `toad_env_t` heap scratch; extend `engine/src/generator.c` with `TOAD_STEP_AWAITING` so any `async function` / `async function*` can suspend/resume stacklessly across `await` without a C stack | `engine/include/toad/types.h` (internal), `engine/src/runtime.c`, `engine/src/generator.c`, `engine/src/vm/vm_exec.c`, `engine/test/test_engine.c` | 63/63 `slate test --preset tests`, 12-target `asan-tests`, `bench_script_ast` (verify zero regression) |
| **S2: Lightweight Event Loop & Remove `coro_executor`** | Implement `script/src/event_loop.{h,c}` (lazy thread + FIFO ready queue + binary min-heap); migrate `timer.c`, `task.c`, `worker_mod.c`, `worker_pool.c`, `script.c` off `coro_executor`; switch `task.sleep`/`yield`/`join` to Promise-returning APIs; migrate tests & examples | `script/src/{event_loop.h,event_loop.c,task.c,timer.c,worker_mod.c,worker_pool.c,script.c,internal.h}`, `script/module.json`, `script/test/*.c`, `examples/*.toad`, `docs/` | 63/63 `slate test --preset tests`, 12-target `asan-tests`, `slate build --preset release`, verify 0 `coro_executor` references in `script/`, benchmark `Promise`/`Async Generator`/`Timer` suites |
| **S3: Micro-VM Stackless Coroutines (`YIELD`/`AWAIT`)** | Add `toad_vm_coro_t`, `VM_OP_YIELD`, `VM_OP_AWAIT`, `VM_OP_END_FINALLY`, and PC-range `finally` tables in `vm_compile.c`/`vm_exec.c`; accelerate scalar/OOP `function*` & `async function` | `engine/src/vm/{vm_internal.h,vm_compile.c,vm_exec.c}`, `engine/src/generator.c`, `engine/test/test_engine.c` | 63/63 `slate test --preset tests`, 12-target `asan-tests`, `bench_script_ast` (target major gains on `Generator Iteration`, `Generator Expressions`, `Async Generator`, `Promise Chain`) |
| **S4 (Optional Follow-up): Async `modules/net` + External Loop Hook** | Expose `toad_script_pump_events()` for WASM/single-threaded hosts; optionally make `http.get`/`post` async Promise-backed via background `CHttp` I/O pool so concurrent HTTP never blocks `env_mutex` | `script/include/toad/script.h`, `modules/net/src/mod_http.c` | Dedicated `test_net_ctx` concurrency & cancellation tests |

---

## 9. Risks & Rollback Strategy

- **`[HIGH]` Re-entrant `await` & exception unwinding in `generator.c` (`TOAD_GEN_KIND_ASYNC_FN`)**:
  - *Risk*: Suspending mid-expression inside `try / catch / finally` or nested `for-await` must preserve exact Toad error line/column, return-value contract checks, and `finally` override rules.
  - *Mitigation*: Reuse `generator.c`'s already-verified frame/operand suspension machinery (`step_try`, `step_loop`, `step_pattern`) and run the entire `test_script_ast` async/Promise/cancellation suite under both Release and ASan.
- **`[HIGH]` Breaking change for downstream Toad scripts calling bare `task.sleep()`/`task.yield()`/`task.join()`**:
  - *Risk*: Existing scripts omitting `await` will receive an unconsumed `AsyncHandle` instead of sleeping/yielding synchronously.
  - *Mitigation*: Document prominently in release notes and `docs/advanced/tasks.md`; emit a clear runtime/validation diagnostic if a script discards an un-awaited `task.sleep`/`yield`/`join` handle or passes a non-`async` callback expecting implicit suspension.
- **`[MED]` Timer drift / spurious wakeups in `ts_event_loop_t`**:
  - *Risk*: `sync_cond_timedwait` spurious wakeups or 64-bit millisecond overflow on `UINT32_MAX` delays.
  - *Mitigation*: Re-read `monotonic_ms()` in a loop after every wakeup, check `now > UINT64_MAX - delay_ms` fail-fast, and retain `test_script_timer` overflow & cancellation regressions.
- **`[LOW]` Rollback**:
  - Each stage (S1, S2, S3) lands as an independent, green-tested commit.
  - S1 and S3 are purely internal to `engine/` and independently revertible without affecting scripts or public APIs.
  - Rolling back S2 reverts the `script/` event-loop switch and restores `coro_executor` + legacy `task.sleep`/`yield`/`join` tests atomically as one commit.
