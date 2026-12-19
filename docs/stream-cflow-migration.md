# Toad `stream.*` → CFlow Migration Matrix

This document is the implementation truth for issue #18. It separates the
Toad language facade from the execution owner underneath it.

## Ownership rule

```text
Toad syntax / source adapters / diagnostics
                 |
                 v
        CMeta graphability contract
                 |
                 v
          CFlow Graph / Plan
                 |
                 v
       AST kernels / typed adapters
```

- Toad owns syntax, source adaptation, script-visible errors, and the
  decision that a region is graphable.
- CMeta owns callable types/effects used for admission.
- CFlow owns graph topology, validation, optimization, Plan execution, and
  result lifetime.
- AST kernels and typed adapters execute the callables inside admitted CFlow nodes.
- CFlow reports failures after admission directly to the script runtime.
- The Engine dispatches registered provider methods on stream values and raises a
  runtime error when dispatch has no implementation for the method.

## Status labels

- **CFlow** pipelines use CMeta admission and a CFlow Plan.
- **Source adapter** constructs a stream value consumed by supported pipelines.
- **Unsupported** pipelines raise a runtime error in the built-in runtime.
- **Provider hook** — dispatch is delegated to
  `stream.<source_kind>.<method>` when such a function is registered.
- **Documented only** — present in language documentation, but this audit found
  no current core factory/test registration. Do not treat it as an implemented
  core source.

## Source matrix

| Surface | Current implementation truth | Execution owner | Migration target |
| --- | --- | --- | --- |
| `stream.of([1,2,3])` | Numeric vector literal | **CFlow** | Complete Phase 1 source |
| `[1,2,3].stream()` | Numeric vector literal facade | **CFlow** | Complete Phase 1 source |
| `stream.of(vectorVar)` / `vectorVar.stream()` | Runtime binding must be a vector | **CFlow** | Complete Phase 1 source |
| `stream.of(listVar)` / numeric `listVar.stream()` | Runtime list is admitted only when every element is number/int64; empty list is allowed | **CFlow** | Complete Phase 1 numeric-list source |
| heterogeneous list | CFlow admission requires a homogeneous numeric list | **Unsupported** | Consider typed element admission |
| map/object `.stream()` | Constructs a stream of map values | **Unsupported** pipelines | Requires typed record/container design before CFlow admission |
| string `.stream()` | Constructs a stream from string lines | **Unsupported** pipelines | Use `stream.text(s).lines()` with a supported terminal |
| `stream.text(text)` | Core factory stores the text and source kind | **Source adapter** | The exact text pipelines below use typed CFlow |
| `stream.text(text).lines().count()` | Borrowed line slices preserve newline/CRLF/trailing-empty-line semantics | **CFlow** | Typed scalar Phase 2 terminal |
| `stream.text(text).lines().collect()` / `.toList()` | CFlow result slices are copied into a Toad-owned string list before source/result cleanup | **CFlow** | Typed owned materialization terminal |
| `stream.text(io.read_file(path)).lines().count/collect/toList` | File I/O remains Toad-owned; evaluated text feeds the same typed line Plan | **CFlow** | Verified Phase 2 file path |
| `stream.text(text).split(sep).count/collect/toList` | Reuses typed borrowed text slices; empty separator is byte-oriented and leading/trailing/adjacent empty tokens are preserved | **CFlow** | Typed split terminals |
| `stream.text(io.read_file(path)).split(sep).count/collect/toList` | File I/O remains Toad-owned; text + separator expressions are each evaluated once | **CFlow** | Verified Phase 2 file split path |
| `stream.text(text).lines().map(line => line.length()).toVector/toList/collect` | Exact capture-free typed MAP: borrowed LineSlice -> double | **CFlow** | First typed text callable vertical slice |
| `stream.text(io.read_file(path)).lines().map(line => line.length()).toVector` | File I/O stays Toad-owned; typed MAP runs in the same CFlow Plan | **CFlow** | Verified file-backed typed MAP |
| `stream.text(text).lines().filter(line => line.length() > 0).count/collect/toList` | Exact capture-free typed predicate: borrowed LineSlice -> bool; FILTER preserves LineSlice output type | **CFlow** | First typed text FILTER vertical slice |
| `stream.text(io.read_file(path)).lines().filter(line => line.length() > 0).count/toList` | File I/O stays Toad-owned; predicate runs in the same typed CFlow Plan | **CFlow** | Verified file-backed typed FILTER |
| `stream.lines(path)` | Listed in language guide, but no current core factory/test registration found | **Documented only** | Either implement as a canonical adapter or remove the stale surface |
| `stream.csv(...)` | Listed in language guide; no current core factory/test registration found in this audit | **Documented only** | Establish provider/factory contract before CFlow migration |
| `stream.json(...)` | Listed in language guide; no current core factory/test registration found in this audit | **Documented only** | Establish provider/factory contract before CFlow migration |
| `stream.xml(...)` | Listed in language guide; no current core factory/test registration found in this audit | **Documented only** | Establish provider/factory contract before CFlow migration |

The core runtime currently registers `stream.of` and `stream.text`. A stream
with `source_kind` may also dispatch member calls through the provider hook
`stream.<source_kind>.<method>`. A scoped value named `stream` uses ordinary
member dispatch.

## Operator / terminal matrix

| Surface | CFlow status | Notes |
| --- | --- | --- |
| `.filter(fn)` | **CFlow** for admitted numeric sources | Callable must pass the current pure/capture-free CMeta admission rule |
| `.map(fn)` | **CFlow** for admitted numeric sources | AST-backed scalar kernel |
| `.reduce(seed, fn)` | **CFlow** when seed is a numeric literal | CFlow seeded reduce requires a numeric literal seed |
| `.count()` | **CFlow** | Scalar terminal |
| `.collect()` | **CFlow** | Map-free vector pipelines produce vectors and pipelines with map produce lists |
| `.toList()` | **CFlow** | CFlow result copied into Toad-owned list before result destruction |
| `.toVector()` | **CFlow** | CFlow result copied into Toad-owned vector before result destruction |
| `.forEach(fn)` | **Unsupported** | Effectful terminal outside current CFlow admission |
| `.filterExpr(expr)` / `.where(expr)` | **Provider hook** | Requires an explicitly registered method |
| text `.lines()` | **CFlow** for supported complete text pipelines | CFlow uses borrowed line slices synchronously; collect/toList deep-copy strings into Toad-owned list storage |
| text `.split(sep)` | **CFlow** for supported complete text pipelines | Empty separator splits by byte; non-string separator yields an empty stream; collect/toList deep-copy token strings |
| text `.map(fn)` | **CFlow** only for exact `line => line.length()`; otherwise **Unsupported** | Uses explicit typed-adapter projection with logical `LineSlice -> double` |
| text `.filter(fn)` | **CFlow** only for exact `line => line.length() > 0`; otherwise **Unsupported** | Uses explicit typed FILTER projection with logical `LineSlice -> bool`; Graph output remains `LineSlice` |

## Phase 1 parity boundary

Phase 1 is the synchronous numeric in-memory slice:

- vector literals;
- bound vectors;
- homogeneous number/int64 lists;
- pure capture-free `filter` / `map`, including unary `!`, `+`, and `-`;
- numeric-literal seeded `reduce`;
- `count`, `collect`, `toList`, and `toVector`;
- interpreter/JIT parity;
- ASan/UBSan/LSan coverage;
- Linux/macOS/Android SDK qualification.

Built-in stream methods outside the supported numeric and text shapes raise
a runtime error. Exceptions from admitted numeric callbacks propagate with
their original values to the surrounding script.

### Cross-statement intermediate streams

CFlow eagerly materializes admitted numeric factories and non-terminal
`map`/`filter` pipelines. The materialized stream can cross an assignment,
a function return, or a function argument.

```text
s = stream.of([1, 2, 3]).map(x => x * 2)
        |
        v
CFlow Graph / Plan (eager)
        |
        v
Toad.Stream.v1
  source = owned numeric vector
  __ts_cflow_materialized = 1
```

The envelope owns only materialized data. It carries no AST, callable,
Graph, or Plan pointer, so statement boundaries do not extend compiler/runtime
object lifetimes. Existing `count/collect/toList/toVector` terminals can consume
that envelope, and pure/capture-free numeric `map/filter` operations on a
materialized envelope are re-admitted as a new CFlow source boundary. Each
assignment remains eager: the resumed Graph/Plan executes immediately and
produces another owned materialized envelope.

## Phase 2 file/data rule

Phase 2 must preserve current eager behavior before introducing incremental
execution:

```text
file / text / format decode
        |
        v
Toad or SaltsUtils adapter
        |
        v
typed boundary value / range
        |
        v
CFlow Graph / Plan
```

CFlow stays format-neutral. CSV/JSON/XML parsing, JSONPath/XPath, DataBind
BindingPlan/ValidationPlan, and file I/O remain outside CFlow.

The Phase 2 text slice now covers both
`stream.text(...).lines().count/collect/toList` and
`stream.text(...).split(sep).count/collect/toList`, including the same
terminals when the text expression is `io.read_file(path)`. It preserves eager
source evaluation and line/token splitting semantics while routing typed borrowed
slices through a synchronous CFlow Plan. `collect/toList` copy each slice into
Toad-owned string storage before the CFlow result and source text are
released. For `split`, the source is evaluated once and its text stays alive
while the separator is evaluated once. Empty separators remain byte-oriented
and empty tokens are preserved. Input exceptions propagate to the enclosing
script, where `try/catch` can handle them.

The first typed text callable slice is also live for the exact
`line => line.length()` MAP. Its contract is deliberately separate from the
numeric callable universe:

```text
logical CFlow type: Toad.LineSlice.v1 -> double
CMeta callable:     sig = INVALID, dispatch = ADAPTER
CFlow admission:    typed-adapter projection with explicit input/output descriptors
Typed kernel:       double kernel(const char *data, int64_t len)
```

The callable is PURE + DETERMINISTIC + TOTAL + NO_ALIAS. The adapter copies
the LineSlice descriptor alignment-safely, passes pointer and length as their
native ABI classes, and never coerces a pointer through `double`. The
FunctionDesc/FunctionAbi pair is used as the control-plane semantic/ABI contract
for the typed adapter, which keeps plugin/native functions on the same canonical
CMeta admission route instead of creating a Toad-private function ABI.
Only the exact capture-free `line.length()` MAP shape is admitted in that slice.

The first typed text FILTER slice admits only
`line => line.length() > 0`:

```text
logical CFlow type: Toad.LineSlice.v1 -> bool
CMeta callable:     sig = INVALID, dispatch = ADAPTER
CFlow admission:    typed FILTER projection with explicit input descriptor
Graph output type:  Toad.LineSlice.v1
Typed kernel:       int64_t predicate(const char *data, int64_t len)
```

The erased adapter converts the nonzero integer predicate carrier to canonical
`_Bool`. CFlow retains FILTER cardinality and preserves the LineSlice element
type through direct execution, normalization/optimization, and compiled Plan
execution. CFlow checks the predicate shape before evaluating the text source.

Before implementing `stream.lines/csv/json/xml`, reconcile each surface with
actual factory/provider registration so the migration does not preserve a
documentation-only API by accident.

## Phase 3 Reactive rule

Reactive/backpressure execution is not implied by the current `stream.*`
syntax. It must be explicitly specified and qualified. Existing file/text
streams are eager today; migration to Publisher/Subscription semantics must not
silently change ordering, ownership, error, or materialization behavior.
