# Toad Architecture

## Overview

Toad is a high-performance embeddable scripting engine with TypeScript-like syntax.
The native runtime parses and validates scripts, then evaluates the AST.
The browser numeric compiler traverses its admitted AST subset to emit C.

## Frontend

### Host capability admission and concurrent initialization

Released with 0.1.2, `toad_script_module_options_t::flags` accepts
`TOAD_SCRIPT_MODULE_EXPLICIT_CALLS`. It preserves the module-options layout and
the zero/default behavior. `reserved0` remains a source-compatible alias; all
other reserved fields must remain zero. Unknown flag bits fail admission.

An explicit-call module closes its callable set over top-level named functions,
the `list` constructor and host functions registered before compilation (excluding
names that collide with global engine builtins so direct builtin lowering cannot
shadow host callbacks). The compiler rejects ambient builtins (including
filesystem, process and clock helpers), imports, unknown calls, callable
rebinding/shadowing, nested/anonymous functions, dynamic member calls, template
evaluation, destructuring and OOP or generator forms before execution. A
bounded table admits at most `max_exports` named functions, including unexported
helpers, with a hard cap of 256. Both legacy execution modes run the admitted
module through the same Host ABI. Existing modules with flags zero retain their
established language behavior.

This is capability admission for trusted embedded computation, not process
isolation. The host owns the effects of callbacks it explicitly registers.
Independent contexts remain confined to their own owner threads; their builtin
module registration now runs once per Script runtime. Engine registry mutation,
sorting and lookup share its owner mutex, and lookups copy entries before
releasing that mutex so later registration cannot invalidate a reflected entry.
The mutex is not held while executing a builtin or host callback. No throughput
improvement is claimed; the synchronized registry has an admission/lookup cost.

Formal regressions are `test_script_host_policy` and
`test_script_host_concurrency`, alongside the existing Host suites. The latter
starts eight owners together and creates/calls/destroys 128 contexts, alternating
the two execution mode values. Thread sanitizer coverage is separate.

### Frontend implementation

The frontend is implemented by `engine`:

- `parser/lexer.re`: re2c lexer.
- `src/grammar/recursive_parser.c` implements recursive descent and Pratt expression parsing.
- `include/toad/types.h`: AST nodes and runtime value shapes.
- `src/validate.c` checks program structure and scopes, then invokes `src/resolve.c`
  (`toad_resolve_slots`) to annotate lexical slot hints (`slot_depth`/`slot_index`) on
  variable, `this`, `super`, and assignment AST nodes within functions, methods, and lexical blocks,
  and marks pure read-only function bodies (`is_readonly_body`) eligible for zero-copy parameter
  borrowing in `eval_call_frame`.
- `src/typecheck/` (`tc_internal.h`, `tc_algebra.c`, `tc_generics.c`, `tc_check.c`,
  `tc_runtime.c`) resolves annotations, infers local types and enforces runtime contracts
  with fast paths for primitive scalar types.
- Runtime execution splits across `src/eval.c` (core AST dispatch & inline slot/scalar fast paths
  via `src/var_inline.h`), `src/eval_access.c` (collection indexing with short stack-buffer keys,
  member access, and nested write paths), `src/runtime.c` (environments, pooled call frames,
  reusable sequence callback frames, lazy var maps, closures, module/binding lifecycle),
  `src/registry.c` (named call/builtin dispatch with root epoch-validated `call_cache` and
  scalar/empty-scratch fast paths), `src/pattern.c` (destructuring patterns, suspendable cursors,
  parameter destructuring), `src/gc.c` (closure-cycle GC, retained-bytes accounting, deep value
  release), `src/class.c` (class/instance metadata with epoch-validated method, field-sync, and
  slot-entry caches), `src/oop.c` (access checks, class definition/instantiation, accessors,
  Promises), and `src/methods.c` (built-in type member/method dispatchers).
- Async/Promise scheduling in `script/src/task.c`, `script/src/timer.c`, and `script/src/event_loop.c`
  runs on a lazy-started single-threaded stackless event loop (FIFO ready queue + $O(\log N)$ binary
  min-heap, with zero `coro_executor` / `minicoro` native stack switching). `async function`,
  `async function*`, `task.spawn`, and `Promise` combinators step stacklessly via `toad_coro_step`
  (`engine/src/generator.c`) and scalar Micro-VM coroutines (`toad_vm_coro_state_t` + `VM_OP_YIELD`
  in `engine/src/vm/{vm_compile.c,vm_exec.c}`). `task.sleep(ms)`, `task.yield()`, and `task.join(id)`
  return `Promise` (`AsyncHandle`) values requiring `await`. Deferred combinator activation
  (`deferred_wait`/`deferred_ready`) drains ready host continuations inline in FIFO order on `await`,
  and flushes un-awaited ready continuations to `ctx->event_loop` when releasing or suspending `env_mutex`.

The parser builds and folds syntax. The script layer manages prepared programs
and the engine evaluates nodes.

## Runtime state and ownership

Ordinary scripts seed unresolved top-level function names for forward calls.
Existing bindings stay visible until execution reaches the replacement declaration.
Host modules seed their definitions before the initializer runs.

The environment's CSTL hash map owns variable names and stored values. Closure
capture, imports, memory accounting and teardown enumerate that table directly.
Maintaining a second copy of every entry required rebuilding it after each write
and could leave stale list pointers after growth. A failed value copy rolls back
a new binding or leaves the previous value in place.

Member dispatch selects the receiver before evaluating arguments. A list variable's
`push` method looks up the writable binding after argument evaluation. The slot is
borrowed only for the append. The list copies the incoming item before growing
its array, so appending a list to itself records its previous contents. Array
growth costs amortized O(1) per append in addition to copying the incoming value.
Borrowed lists need an independent copy on the first write. Earlier arguments,
indexed receivers and loop inputs may need snapshots across script execution,
which costs space proportional to the values copied.

Engine stream dispatch borrows the receiver for registered provider methods.
CFlow executes admitted built-in pipelines. Unsupported stream methods raise
a runtime error.

The parser leaves floating equality, division, and remainder in the AST. Native
execution applies its existing tolerance rules, and browser numeric AOT emits
those operators using its IEEE behavior.


A context keeps variables, functions, imports and plugin handles between calls.
Keeping every parsed tree until shutdown made alternating sources accumulate
even when no function escaped. Freeing a tree immediately on source change
would invalidate callbacks and nested imports. The runtime separates these
lifetimes as follows.

- Under the context lock, the prepared slot, each active evaluation and each
  occupied compatibility cache slot hold references to a program. The final
  release frees its copied source and AST arena. Memory statistics count each
  program once. Admission checks the context quota before executing statements.
- `toad_script_run` reuses the current source. `toad_script_run_jit` also checks
  a fixed-size cache keyed by source and environment structure epoch. Cache
  replacement releases the previous entry. Both paths call the AST evaluator.
- Ordinary scripts and Host initializers register top-level functions first.
  Only Host initializers skip export metadata calls. A function snapshot owns
  its parameter and body syntax. Copying this syntax costs memory per live
  definition but preserves escaped values across source changes and rebinding.
- A call selects the returned value before cloning it into its caller. The
  local owner releases the original before destroying the frame. CFlow borrows
  the calling environment for synchronous evaluation and uses the context for
  plugin lookup.

Existing callers keep their API and mode constants. Contexts have no persisted
program format. To roll back, drain active work and recreate contexts with the
previous runtime and matching engine build.

## Choosing a program lifetime

| Entry point | Owner and work per call |
|---|---|
| `toad_script_run` | The context prepares the source and can reuse a matching prepared program. |
| `toad_script_compile` and `toad_script_exec` | The caller owns the validated plan. Execution borrows it, charges its bytes to the active context and uses that context's bindings. Free the plan after the final call. Sequential reuse across contexts is supported. |
| `toad_script_run_jit` | This compatibility name selects the bounded AST cache. It generates no machine code. |
| `toad_script_compile_ast` and `toad_script_exec_ast` | Internal preparation and execution of the context slot. Benchmarks use this pair to measure execution separately. |

Keeping a detached plan lets a host alternate programs without evicting
the prepared slot. A detached plan consumes caller-owned memory between
calls. It stays alive until `toad_script_compiled_free`. A nested callback
can temporarily replace the prepared slot. Execution keeps the original
program alive and restores it when the callback returns.

## Language state across runs

The parser retains syntax in its arena. Validation uses temporary symbols
and flow refinements. Explicit annotations and checked expressions retain
resolved trees in syntax storage. Generic instantiations and record utilities
use the same field, tuple and union checks as direct annotations. A separate
copy budget counts repeated occurrences in a shared type tree. This bounds
the expansion of nested generic aliases before copying. Intersections,
conditional branches and mapped properties share the resolution budget.
A conditional pattern accumulates inference candidates in validation
storage. Each alternative restores the previous list on failure. Only
the true branch sees the inferred symbols. A mapped key is resolved in
the original key scope before the value is projected. A tuple stores
optional positions in the fixed sequence and the rest array separately.
Worker cache keys include the assertion kind, qualifiers, literal payload
and type children.

Template types alternate literal spans and placeholders. Finite products
reduce to ordinary literal contracts. Open patterns keep their spans for
the same bounded, left-to-right matcher used for inference. The checker
charges both generated nodes and generated text to the expansion budget.
A dependent key, index or string operation retains already-resolved type
parameters. Substituting them in the receiving frame avoids modifying shared
syntax while another invocation uses different type arguments. A local
that escapes takes a durable copy. Validation of a one-off assertion uses
scratch storage so a loop cannot grow the frame with each assertion.

A generic callable owns a local type parameter list beside its result.
This keeps constraints and defaults alive when a record is copied or a
function crosses a script boundary. Structural checks compare the two
signatures using the same placeholders. Dispatch binds the arguments by
position to the implementation's local names. The syntax tree layout
and the worker codec are unchanged.

Operators over a shape that is still unknown retain resolved operands
in the syntax arena. A conditional stores its subject, test and two
branches in order. A mapped type stores its domain, local key, optional
renaming expression and value type. Substitution visits only the selected
conditional branch and computes mapped names before values. Local keys
and captures shadow outer parameters. Comparing two signatures accounts
for those binders by position and checks all operands, including the key
argument to `Pick`. A concrete call uses the same operator implementation
as an ordinary annotation.

A concrete index lookup and a conditional with a closed test can
borrow one selected type for a synchronous return check. The view
lives on the call stack through result materialization. A projection
that may require distribution, capture, optional fields or more type
substitution uses the general resolver. Stored bindings and suspended
invocations copy their contracts into the owning arena.

Sequence callbacks share the direct call inference rules. The callback
arguments are stored at the collection call site, so two uses of one
function can have different element types. The synchronous dispatcher
borrows that site through the callback's last use. Builtin selection
still honors registrations before applying the core adapters for
`Array.from` and `sort`. No callback metadata lives in global state.

A predicate stores the subject's parameter index and a resolved type
on its boolean result. Parameter names may differ across implementations.
The evaluator records membership before the body can reassign the parameter
and checks the returned boolean in both directions. The callback fast path
uses the same check. Narrowing is limited to a variable at a direct call.

An assertion signature carries the parameter index on a `void` result.
The call retains the original argument until the normal or exceptional
exit. A normal exit validates the asserted type or truth value. An
exception bypasses this check and releases the retained argument. A
plain `void` callback cannot implement an assertion signature.

A `const enum` stores keyed literals on a type alias. Validation
resolves the visible binding and lowers each member read to an ordinary
literal in the syntax arena. Runtime scopes and the checker share the
walks for lexical declarations and hoisted variables. Local declarations
therefore hide outer enum members even before initialization. Normal
enums retain their runtime table and reverse lookup.

A `declare const` declaration gives existing data a block-local contract.
The checker attaches the resolved input type to each reference. A retained
closure or generator owns those references with its copied AST. Storing
the host value in a plan would freeze the first context's input. Installing
a constant in the environment would change later programs. Checking at
each read avoids both dependencies, at the cost of visiting collection
elements on each read. Numeric CFlow materialization reads the binding
directly, so it performs the same check before allocating the input buffer.
Names introduced by a new local declaration keep their own mutability.

A `declare function` node is an erased value declaration. Its signature
has the block's lexical scope. The checker persists each specialized
direct call in the program and the evaluator checks expanded arguments
before invoking the existing registry. No function pointer is stored in a
plan, so another context may supply its own implementation.

Promise constructors and chained calls borrow the submitting site during
synchronous admission. The task copies the source location and concrete
types into its own arena before invoking the executor or claiming an input.
This avoids constructing a second script function just to validate a
result. An escaped resolver retains the ticket and the chosen branch.
The scheduler checks an adopted result once it has settled and keeps
the first completion. See [task ownership and cancellation](advanced/tasks.md)
for the bounded registry and the release protocol.

The checker hoists declaration names. It prepares a signature on first
reference or declaration in the declaring block's lexical scope. Aliases
and interfaces resolve their arguments in the caller and bind defaults
in declaration order. A later program containing only untyped calls may
still require validation when it references a retained generic declaration.
The scope pass identifies those calls using metadata without invoking user
code. Validation copies concrete arguments into the caller's syntax.

Class syntax retains an optional base type followed by the implemented
interfaces. Validation resolves the interfaces to a structural contract.
The class owns an independent syntax copy. Each instance retains its
class and stores a projection for every generic class in the prototype
chain. The declaring class selects the concrete arguments for inherited
methods, fields and accessors. This avoids changing shared class state
when two instances use different arguments.

Synchronous calls can borrow concrete type arguments until the caller
resumes. Capturing a closure or suspending a generator requires a durable
copy. A generic factory resolves references to its caller's parameters
before storing them in the new instance. This costs memory per instance
and avoids generating a separate executable or method body per type.
The host ABI and the browser numeric subset stay independent of these
runtime projections.

Functions borrow parameter metadata from a retained definition during a
call. An escaping closure owns its definition and shares only the captured
bindings through stable cells. This avoids copying an entire environment
and lets sibling closures see updates. Each loop iteration publishes new
cells for captured lexical names. Suspended generators own their frames,
iterator state and pending cleanup. At a collection boundary the runtime
discounts internal references, traces remaining roots and frees unreachable
cycles. This adds traversal work at collection boundaries and allows
recursive closures and suspended iterators to be released before shutdown.

The parser resolves each labelled jump to a count of intervening loops
and switches. Only this integer is copied into the flow node. A loop or
switch consumes its own jump and forwards more distant jumps with a
decremented count. The pending completion saves the count across iterator
close and `finally`, including a suspended `finally`. An abrupt exit from
the cleanup replaces the pending jump.

A generator uses heap frames for syntax continuations. Each
frame borrows immutable syntax from the definition. A private copy of the
parent node refers to owned values for operands evaluated before a pause.
The interpreter consumes these values in order. An abrupt completion drops
the pending operands and unwinds through `finally`. This keeps the native
stack out of suspended state and allows independent iterators to share
one program. The collector traces saved operands, iterator values and
getter results as well as local bindings.

A destructuring pattern that can suspend evaluates its source once.
The pattern walker saves a path of child indices and tuple positions
when it requests a missing default. Resuming visits only the active
path, with space proportional to nesting plus staged assignment values.
A separate eager pass over defaults would evaluate absent and present
items alike and break declaration order. The normal walker performs
the same binding checks. The collector follows the source snapshot and
each staged value. Unwinding discards them and leaves committed side
effects of earlier declarations in place.

Synchronous array patterns keep a cursor over the current iterator.
Only a rest target collects the remaining stream. On suspension each active
level owns the current item and the iterator close obligation. Explicit
unwinding closes the innermost iterator first and preserves an existing
throw. Passive collection releases the saved references without invoking
script. The enclosing frame detaches the cursor before running finalizers.

Repeated loop resumes recycle up to four cleared frames per generator
and one cleared operand buffer for each of the sizes one and two. This
bounds idle storage independently of loop count and AST depth. The
retained-byte counter includes that idle storage. Completion and
collection both free it. Larger buffers and copied child arrays are
freed on every pop. Removing this reuse only changes allocation cost.

Async generators use the same continuation representation. Calls bind
their parameters immediately, retaining the instance for a method. Each
resume submits an ordinary scheduler task with a retained iterator and
an input snapshot. A task holds one slot through consumption. The
scheduler mutex protects links between requests for the same iterator.
Admission finds the tail in the bounded registry, with O(capacity) worst
case lookup. Completion, cancellation and submission rollback detach
the request and wake the next head if necessary. The environment lock
is released across executor waits. A dependency walk over active slots
detects self-delegation without recursing on the C stack.

Scheduling per request costs more than synchronous iteration but leaves
a paused iterator free of an executor stack or idle task. A separate
unbounded request queue would bypass admission and cancellation. Existing
programs require no data migration. The async syntax needs the Script
scheduler. To withdraw this feature, reject the new grammar forms and
remove the private submit hook together. Bare Engine execution still
supports synchronous generators.

A variable slot can move when the environment table grows. Member updates
remember a binding revision and reacquire a slot after evaluating user code.
Assignment prepares the replacement before releasing the old value. A
failed contract check preserves the previous binding. A script can still
observe other side effects of a failed expression.

Nested writes select the root and each key before the right-hand side.
A key or the right-hand side may call other code or yield. Rechecking a
pointer alone could accept a replacement at a reused address. Instance
and static fields therefore have individual revisions in the private
field table. Direct writes to a list or map can change one slot in place.
The root tracks the selected first slots of active nested writes, using
the closure-chain lock for link changes. A successful direct store marks
matching selections as replaced. This costs a scan of active selections
on those stores and leaves writes to unrelated slots valid. Deeper edits
commit a new binding or field through the same checked path. Completing,
abandoning or collecting a frame releases its selection. These details stay
private to the evaluator and do not change the host data format.

`sequence.c` owns array callbacks, stable sorting and collection helpers.
`iterator.c` shares iteration and cleanup between loops, generators and
collection consumers. Stable merge sorting uses O(n) auxiliary indices and
O(n log n) comparisons. Snapshots keep the input alive across callbacks.
The class table records whether overloads exist. Single-candidate calls
avoid key formatting when arity and types match. Overloaded dispatch uses
the complete runtime tags before considering broader declarations.

The class retains receiver-dependent field expressions as initializer
bodies. Construction copies ordinary defaults, then evaluates these bodies
and generic initializers from base to derived class before the constructor.
An initializer failure propagates through the same call-frame cleanup as
a method failure. A stored arrow captures its own receiver.

Class accessors use ordinary method bodies and a class-owned index of
getter and setter pairs. The index borrows method pointers from the same
class. It is rebuilt when cloning a class. Structural checks inspect
signatures without running getters. Each accessor call retains the
receiver until the return contract has been checked. A nested update
owns a snapshot of each getter result until the setter finishes or the
update fails. Rechecking the selected path never invokes a getter again.
Reflection and host data binding still describe stored fields independently
of computed properties.

For a coordinated rollback, drain tasks, release caller-owned plans and
recreate contexts using a matching engine, script runtime and headers.
Revalidate sources against the selected parser before deployment. New
syntax and type operators require the corresponding frontend and runtime.

## Runtime Helpers

The interpreter calls C helpers for dynamic and host-owned operations.

- environment load/store
- string/list/map/vector operations
- module dispatch
- OOP class definition, instance creation, member access, method dispatch, `super`, and `instanceof`
- parser/data binding, file, datetime, math/statistics, and plugin-backed functionality

Helpers propagate failures through the environment and context diagnostics.

## Modules

Core built-ins live under `engine/src` and optional extensions live under `modules/*`.

The engine registers the core, math, statistics, string, regex and I/O
functions. The [module manifest](../modules/module.json) selects time-series,
technical analysis, finance and networking extensions. The host uses
[DataBind class metadata](../script/src/databind/class_databind.h) for
structured values crossing the native boundary.

## Error Policy

Parsing and validation use `TOAD_SCRIPT_ERROR_PARSE` and
`TOAD_SCRIPT_ERROR_VALIDATE`. Execution reports runtime errors, cancellation
or quota exhaustion through the context. Recreate an exhausted context before
running more scripts.

## Testing

Run `slate test --preset tests` for the native suite. The AST core tests
cover source replacement, cache eviction, function lifetime and quota errors.
The CFlow runtime tests cover local source and separator bindings. Host,
task and worker tests exercise retained results and callbacks across calls.

## Split SDK migration (2026-11-12)

The former Salts aggregate SDK has separate owners: SaltsBase provides native
systems primitives, parsers, TinyTest and coroutine execution; CMeta provides
reflection, CFlow, containers and Plugin; SaltsUtils provides DataBind; CNet
provides networking and cryptography. Toad consumes their installed
public targets and headers, with no replacement algorithms or compatibility
aliases. File/process ownership and error returns stay with Base, graph
execution stays with CFlow, and script policy stays in Toad.

Keeping the old aggregate SDK beside the new packages would mix Plugin,
reflection and native-system ABIs across module boundaries. Rewriting the
network module to bypass CHttp would duplicate protocol ownership. The chosen
approach is therefore to rebuild the existing integrations against the split
public SDKs and fail at incompatible published dependencies. It affects the
frontend, interpreter/JIT, native modules, host/plugin headers, tests, Slate
SDK manifest and CI dependency roots. UUID storage remains 16 canonical bytes;
the native helper now accepts Base's UUID array and copies it without retaining
a borrow. All C/C++ hosts and plugins must be recompiled together.

Version selectors belong to the parent environment/.env and same-name CI
variables. Release metadata and receipts identify the restored bytes. Slate
resolves the required packages and generates the Ninja graph. The `tests` and
`benchmarks` presets select their respective suites.
Normal configure never clears caches or upgrades SDKs implicitly. Roll back by
selecting the prior coherent SDK family with its matching source revision and
separate installation directories, then configuring fresh; never combine ABI
families or overwrite another version's SDK.

Split SDK migration was subsequently qualified and published starting with
Toad 0.1.0 (using CHttp 0.1.0, CNet 0.1.12, SaltsUtils 0.1.4, CMeta 0.1.7,
SaltsBase 0.1.8, and vcpkg-cache 0.1.3). See `docs/releases/` for exact
per-release verification records.

## Native ABI v4 and AST Runtime Refactor (2026-12-25)

### Background & Options Considered

Profiling the AST interpreter after MIR-JIT removal showed structural overhead from:
1. An 88-byte by-value `toad_value_t` (including a rarely used `storage_aux` field,
   40-byte `datetime_t`, 48-byte `toad_enum_value_t`, 40-byte `list`, and 56-byte `function`).
2. Per-call `malloc`/`free`, eager `hash_map_t` initialization, 256-byte `error_msg` zeroing,
   and unnecessary closure-chain spinlock acquisition on ordinary child frames.
3. Unconditional `try_fast_expr` stream probing on every assignment and non-stream call,
   and an O(capacity) linear key scan in `toad_map_delete`.
4. A monolithic 6,798-line `engine/src/typecheck.c` without primitive fast-paths for
   hot runtime contract checks (`toad_type_accepts`, `toad_check_value`, `toad_bind_contract`).
5. ~700 lines of dead MIR-JIT OOP lowering helpers still exported in `<toad/engine.h>`,
   and `net_ws_owner()` returning `NULL` instead of isolating per-task WebSocket slots.

Candidates evaluated:
- **Full bytecode VM rewrite**: highest theoretical loop throughput, but higher risk,
  longer migration window, and larger impact on generators/CFlow/Host ABI.
- **In-place AST runtime + Native ABI v4 refactor (selected)**: preserves 100% of script
  semantics and Host ABI v1 compatibility while shrinking `toad_value_t` by 45.5%,
  eliminating hot-path allocations/locks/scans, splitting `typecheck` into four parallel
  units, removing dead MIR-JIT OOP lowering exports, and wiring task-isolated WebSockets.

### Key Changes & Tradeoffs

- **Native ABI v4 (`TOAD_SCRIPT_NATIVE_ABI_VERSION = 4`)**: `toad_value_t` is packed to
  48 bytes on 64-bit (`_Static_assert(sizeof(toad_value_t) == 48)`). `storage_aux` is removed
  (enum/flags pack `type_name\0symbol\0` into one `mem_buffer_t *storage`), `toad_datetime_t`
  packs to 16 bytes, `list` packs count/capacity/heap_owned into 24 bytes (capped at 2^31-1
  elements with overflow fail-fast), and function metadata (`arg_count`, `access_level`,
  `is_static`) lives in the 16-byte header (`aux16`/`flags`). Native plugins and C hosts
  using `toad_value_t` directly must be recompiled against ABI v4.
- **O(1) map deletion**: `engine/src/map.c` stores `toad_map_entry_t` (`{key, value}`) inside
  the CSTL hash map so `toad_map_delete` recovers the owned key pointer in O(1) without
  `toad_map_find_key_slot`.
- **Evaluator & frame hot paths**: per-root bounded call-frame freelist (up to 16 frames)
  shared by non-generator calls and lexical blocks; lazy `hash_map_t` initialization with
  8 inline frame slots and a 16-slot direct-mapped pointer cache (epoch-validated) for
  root/module maps; skipping the closure-chain spinlock on ordinary child frames; syntactic
  + atomic-flag gating before invoking `try_fast_expr`; inline scalar drop, scalar binary
  op, and primitive-contract scalar assignment fast paths.
- **Modular typechecker**: `engine/src/typecheck.c` is split into `engine/src/typecheck/`
  (`tc_internal.h`, `tc_algebra.c`, `tc_generics.c`, `tc_check.c`, `tc_runtime.c`), with
  O(1) primitive fast paths in `toad_type_accepts`, `toad_check_value`, and `toad_bind_contract`.
- **MIR-JIT cleanup & task-isolated WebSocket**: removed 21 unused `toad_oop_*_numeric` /
  `*_cached*` / `*_mono*` / `toad_member_call_checked_*` MIR-JIT lowering helpers from
  `<toad/engine.h>` and `engine/src/runtime.c`; added `toad_script_current_task_token()` so
  `modules/net` isolates per-task WebSocket clients; aligned `docs/advanced/tasks.md` with
  the synchronous `CHttp` contract.

### Migration & Rollback

Rebuild all native plugins and C/C++ hosts together against the ABI v4 headers and updated
`toad_script` export table. Roll back as one coherent revision across `engine/`, `script/`,
and `modules/net/` without mixing ABI v3 and ABI v4 binaries.

## Lightweight Scalar Register Micro-VM and Small-Object Fast Paths (2026-12-26)

### Design & Ownership

Following Lua 5.4 / Luau register-VM principles, hot scalar loops, functions, OOP methods,
getters/setters, closures, scalar generics, and vector sequence callbacks compile lazily into
immutable 32-bit 3-address register bytecode (`engine/src/vm/vm_internal.h`, `vm_compile.c`,
`vm_exec.c`) stored directly in `ast->arena` (zero public ABI v4 change; `toad_node_copy`
clears `bytecode` to `NULL` so concurrent worker clones stay independent).

- **Register & call-frame representation**: 16-byte unboxed scalar `toad_reg_t`
  (`number`/`int64`/`bool`/`null`/`unset`), a flat 512-register stack (8 KB), and a flat
  128-frame `CallInfo` stack. Deep recursion delegates back to `eval_call_frame` with exact
  quota/safe-point synchronization.
- **Covered constructs**:
  - Hot `for`/`while` scalar loops with fused `FORPREP_I`/`FORLOOP_I`, inverted `while`/general-`for`
    loops with fused `LOOP_JMP`, constant-RHS compare-and-jump (`JGE_K`/`JGT_K`/`JLE_K`/`JLT_K`),
    fused modulo-branch (`MODK_JNZ`/`MODK_JZ`), fast power-of-2/32-bit integer `DIV`/`MOD`,
    math intrinsics (`MATH1`/`MATH_MIN`/`MATH_MAX`), and COW-checked vector indexing
    (`VEC_GET_F`/`VEC_SET_F`/`VEC_ADD_F`).
  - Scalar functions (`CALL_VM`), closure upvalue cells (`GETUPVAL`/`SETUPVAL`/`CALL_FREE`),
    call-site monomorphized scalar generic functions and methods, 32-byte power-of-2 stride OOP
    inline-cached scalar fields (`GETFIELD_IC`/`SETFIELD_IC`), instance/super methods
    (`CALL_METHOD`/`CALL_SUPER`), and compiled `get`/`set` property accessors (`++`/`--` included).
  - Dispatch & ABI hygiene in `vm_exec.c`: pointer-passed `toad_reg_t`/`toad_value_t` helpers
    (preventing 16B/48B Windows x64 struct-by-value stack copies), outlined `VM_NOINLINE`
    slow call/error helpers without taking the address of hot budget counters, and a zero-byte
    per-site inline-asm barrier in `VM_NEXT()` to prevent LLVM tail-merging from collapsing
    computed-goto indirect branches.
  - Batch vector sequence callbacks (`toad_vm_exec_vector_seq`) using stack-allocated ephemeral
    bytecode chunks without heap allocation.
- **Semantics & kill switch**: preserves Toad float equality (`1e-9`), division-by-zero
  (`1e-15`), `int64` overflow fail-fast, `null -> 0`, quotas/safe points, COW vectors, and
  OOP visibility/readonly/contract rules. Unsupported or non-scalar constructs fall back
  transparently to the AST evaluator. `TOAD_VM_ENABLED=0` or `toad_vm_set_enabled(0)` disables
  bytecode execution at runtime.
- **Small-object, sequence, and generator runtime fast paths**:
  - `engine/src/map.c` keeps up to 4 short-key entries (`< 24` bytes) inline inside
    `toad_map_storage_t` with lazy `mem_pool_t` and `hash_map_t` allocation, atomically
    upgrading to the CSTL hash map on the 5th key.
  - `engine/src/sequence.c` and `engine/src/runtime.c` extend `toad_seq_fast_begin/call/end`
    to `toSorted` and `Array.from`, supporting readonly borrowed object/string parameters and
    move-returning self-contained owned objects when the callback arena is empty.
  - `engine/src/generator.c` adds a 16-slot direct-mapped `contains_yield` cache per generator,
    avoids full-struct `memset` on recycled frames/expressions, and short-circuits inline
    scalar clones.
  - `engine/src/class.c` replaces each instance's per-object CSTL `hash_map_t` (`field_table_t`)
    with an arena-allocated `instance_meta_t` that holds up to 4 field slots, usage flags,
    CMeta projections, and per-slot revisions inline (growing to heap arrays only past 4 fields),
    and `engine/src/oop.c`/`runtime.c`/`gc.c` retain an instance's owning class directly in
    `toad_var_table_t::owner_class` rather than binding `"@class"` into a heap variable map.

