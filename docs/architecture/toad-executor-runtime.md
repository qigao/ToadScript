# Toad Executor Runtime

## Decision

Toad no longer accepts or stores a CoroNet context, cancellation token,
or callback-post executor. Each context created by the public initialization
API owns a Salts coroutine executor with one shard and a re-entrant evaluation mutex
(`env_mutex`). Script tasks and timers run only on that shard, and both host
thread execution and shard callbacks serialize root-environment access via
`env_mutex` (releasing it across every coroutine yield/await suspension). An
Engine environment is therefore never concurrently evaluated by two threads or
callbacks.

The private Worker context runs the synchronous Host module and instance APIs
on its owning OS thread. Worker execution uses that thread directly.

A Task waiting for a Worker registers its await with the Task scheduler and the
Worker slot. The pool mutex protects the join claim and the borrowed await
handle. Completion and Task cancellation can both signal the await. The
resumed Task detaches it before consuming the result or abandoning the join.
Context teardown closes Worker admission, drains the executor and joins the
Worker threads before destroying the executor.

> [!NOTE]
> Network I/O in `modules/net` (`CHttp`) is currently synchronous and
> caller-driven. Invoking blocking HTTP/WebSocket calls inside a task or timer
> blocks the sole executor shard until the I/O returns or times out; cooperative
> cancellation does not interrupt in-flight `CHttp` socket waits.

## Language-level async

The parser lowers `async function` to a parameter-binding function that submits
its body as a callback through an internal call. The AST evaluator uses the
managed-value path for the resulting `AsyncHandle`. The callback carries a
retained closure snapshot with its syntax and captured bindings. The Task slot
owns the callback from admission through completion and retains the result and
exception until consumption. The Task capacity and memory policy bound admission.

Each async slot accepts one await claim. A host thread waits for the
executor finalizer with the evaluation mutex released. A coroutine waits
through the executor's suspension slot and detaches its waiter before resuming
or reporting cancellation. The consumer copies the result or thrown value into
the receiving environment and returns the slot to the registry. An outstanding
async handle prevents registry resizing. Context shutdown follows the Task
cancellation and drain protocol.

The earlier syntax discarded the modifier and ran the body synchronously.
Use an ordinary `function` for synchronous calls or await the handle at the result
boundary. The task and AST tests cover admission, nested awaits, cancellation, managed
results, and exception propagation. A rollback must restore the parser, AST
dispatch, Task registry and associated tests together.

## Data and ownership protocol

| Item | Owner | Transfer and terminal rule |
| --- | --- | --- |
| executor | `toad_script_ctx_t` | Created during context initialization; shutdown and destroy occur only after task and timer registries stop admitting work. |
| task/timer job slot | registry | A successful Executor submission borrows the slot until exactly one run or cancel callback and its finalize callback finish. Terminal results remain in the slot until `release` or registry shutdown. |
| script callback and child environment | job slot | Retained before submission; released exactly once by the executor finalizer after execution or admission cancellation. |
| await handle | executor coroutine | Borrowed generation-checked handle. It is consumed by `await`, `await_for`, or `await_abort`; it is never retained after a suspension completes. |
| cancellation | job state under registry mutex | A cancel request wins only from a nonterminal state. It completes a stored join await, and running jobs observe the request at yield/sleep/join and execution boundaries. |

The producer topology is MPSC: host threads may request cancellation or create
jobs, while the sole executor shard evaluates callbacks. The registry mutex is
the authoritative state store. The executor queue is bounded by the configured
task capacity; full or closed admission fails without transferring callback
ownership.

## State transitions

`RESERVED -> SCHEDULED -> RUNNING -> {COMPLETED, FAILED, CANCELLED}`.

`WAITING` is a running job suspended in a Salts Executor await slot. A cancel
request moves a nonterminal job to `CANCELLING`, publishes a cancelled status to
its active await when present, and the shard performs the only terminal cleanup.
No host thread resumes a coroutine directly.

Timers are executor coroutines: `after` waits with `await_for`; an
`every` timer repeats that wait while its job remains scheduled. Timer callbacks
therefore share the same serialized evaluator shard as tasks. There is no
external timer wheel or CoroNet event loop to outlive context teardown.

## Failure and shutdown

- Invalid capacity, executor creation failure, queue saturation, stale awaits,
  or a closed executor fail fast and leave callback ownership with the caller.
- `toad_script_free` rejects self-reentrant calls from an executor callback on
  the context's own shard (`TOAD_SCRIPT_ERROR_STATE`). Otherwise it first closes
  both registries, requests cancellation for their accepted jobs, waits for the
  executor drain, then releases registry storage and destroys the executor.
- A task that never reaches an await/yield boundary (or blocks inside synchronous
  `CHttp` I/O) cannot be pre-empted; this is explicit cooperative cancellation,
  not a hidden fallback.

## Verification

Cover admission limits, callback completion, timer firing, cancellation before
and during await, join completion-before-suspend, executor shutdown drain, and
equivalence across AST entry points. Run the focused Toad task, timer,
basics and AST suites with the `tests` preset.
