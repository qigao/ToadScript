# Worker parallel execution

The built-in `worker` API runs closed script functions on a bounded pool of
OS threads. Workers copy their arguments and results. Each Worker caches up
to eight compiled modules and creates a fresh instance for each job or map
chunk. Mutable values in the submitting script stay local.

```javascript
function double(x) {
    return x * 2;
}

h = worker.spawn(double, [21], {mode: "jit", timeout_ms: 5000});
answer = await h;
```

`worker.spawn(target, args?, options?)` accepts a named script function,
a function expression, an arrow function, or a record with `module` and
`entry` strings. A module path is resolved relative to the current script
directory when available. The module must declare its callable entry with
`export("name")`. Function targets accept identifier parameters and must
receive surrounding variables explicitly as arguments. Worker modules run
with the Host explicit-call policy. It permits their own named functions,
`list` and `export`, and rejects ambient plugin calls and imports.

Arguments can be supplied as a list or vector. The transfer format supports
null, booleans, integers, numbers, UTF-8 strings, arrays, and records.
Arrays arrive as lists. Options accept `mode` with `"interp"` (the default)
or `"jit"`, and a positive integer `timeout_ms`. The timeout is measured
with a monotonic clock and includes admission, queue time, and execution.
Execution interruption is cooperative at Host call safepoints.

## Batch mapping

`worker.map(items, fn, options?)` accepts a list or vector and a one-argument
script function. It returns one handle for the entire batch. Chunks run in
parallel and the resulting list follows input order. An empty input produces
an empty list. If several items fail, the join reports the failure with the
lowest input index.

```javascript
function square(x) {
    return x * x;
}

h = worker.map([3, 1, 4, 2], square, {chunk_size: 2, mode: "jit"});
values = await h;
```

Set `chunk_size` to a positive integer to select the number of items per
chunk. The default divides the input among the configured Worker threads.
The pool reserves capacity for all chunks together and retains those slots
until join. Cancellation and timeout apply to the entire batch.

For vectors, the submitting thread copies the numeric data once into a
job-owned buffer. Workers borrow disjoint ranges from that immutable
snapshot. Result assembly moves the chunk buffers and copies their value
descriptors, preserving the transfer limits on the complete result.

## Joining results

`await handle` and `worker.join(handle)` consume a handle once and return
its result. Worker errors, timeouts, and cancellations are raised at the join.
`worker.join_all(list(a, b))` consumes handles in list order and returns
results in that order. If a job fails, joins completed earlier stay consumed
and subsequent handles stay available. `worker.cancel(handle)` returns
`true` if it first requests cancellation before the job reaches completion.
Join the handle to collect its final outcome and release its slot.

Cancellation and `timeout_ms` are checked at dispatch, at compiler phase
boundaries, and at runtime safe points in module initialization and export
execution. A compiler phase or a synchronous native helper can finish before
the next check. For `worker.map`, one deadline applies to the whole batch.

At the top level, joins wait synchronously on the host thread. In a
`task.spawn` callback, an outstanding join suspends the current Task and
releases the evaluation mutex. Other Tasks and timers on the same executor
can run while it waits. A timer callback can submit a Worker and delegate its
join to a Task.

```javascript
id = task.spawn(() => {
    h = worker.spawn(x => x * x, [7]);
    return await h;
});
```

The pool admits up to 64 slots per context. A spawn uses one slot and a map
uses one per chunk. Completed handles still occupy their slots until joined.
Each pool starts on first use with up to eight threads, depending on the host
CPU count. Workers cannot create nested Worker pools. Each submission captures
the current context's limits for transferred values and instance memory.
Worker script calls can be nested up to 32 frames.
Context shutdown stops admission, cancels unfinished jobs, and waits for
Task waiters and Worker threads before releasing pool storage.
