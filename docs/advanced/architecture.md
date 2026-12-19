# Toad execution paths

The native script runtime interprets validated ASTs. For a program that
runs once, call `toad_script_run`. For repeated work, compile a caller-owned
plan with `toad_script_compile` and pass it to `toad_script_exec`. The name
`toad_script_run_jit` remains on the bounded AST cache entry point.

## Implementation map

| Responsibility | Source |
|---|---|
| Tokenization, syntax and copying | `engine/parser/lexer.re`, `engine/src/grammar/recursive_parser.c`, `engine/src/grammar/parser.c` |
| Scope validation and types | `engine/src/validate.c`, `engine/src/typecheck.c` |
| Evaluation and runtime values | `engine/src/eval.c`, `engine/src/runtime.c`, `engine/src/value.c` |
| Stateful iteration and collections | `engine/src/generator.c`, `engine/src/iterator.c`, `engine/src/sequence.c` |
| Classes and member dispatch | `engine/src/class.c` and the OOP helpers in `runtime.c` |
| Context, imports, plans and caches | `script/src/script.c`, `script/src/ast_exec.c` |
| Managed tasks and workers | `script/src/task.c`, `script/src/worker_mod.c`, `script/src/worker_codec.c` |
| Stream operations | `script/src/graph/` |
| Standalone numeric C output | `script/src/aot.c`, `script/src/aot_emit_c.c` |

## Boundaries

A script environment owns its bindings. Calls and blocks have local scopes.
Captured variables survive through shared cells. Live functions own their
syntax, and a paused generator owns its continuation and cleanup state.
The [architecture notes](../ARCHITECTURE.md#runtime-state-and-ownership)
describe the transition from one run to the next, including quota accounting
and rollback. See the [memory policy](memory-policy.md) for the lifetime of
borrowed data and the limits of the byte counters.

The [task runtime](tasks.md) schedules asynchronous work. Each async result
has a single consumer. [Workers](workers.md) have isolated contexts and
admit only supported values and syntax. The numeric [browser pipeline](../../README.md#compile-numeric-toad-functions-for-browsers)
emits C for a restricted set of functions. Unsupported inputs produce errors
before output is published.

## Verification

Run `slate test --preset tests` for native execution. The
[script test guide](../../script/test/README.md) describes targeted tests,
the ASan configuration and the four benchmark paths. Run
`slate test --preset wasm-tests --label wasm` to exercise the browser
compiler, exported functions and rejection cases.
