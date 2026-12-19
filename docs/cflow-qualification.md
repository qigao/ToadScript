# CFlow Qualification Gate

This document is the release gate for Toad issue #19 and the final
cleanup gate for #18.

## What is being qualified

Toad keeps the `stream.*` language facade, but graphable regions are
executed by:

```text
Toad AST
  -> CMeta callable/type admission
  -> CFlow Surface Graph
  -> normalize / optimize
  -> compiled CFlow Plan
  -> AST kernels and typed adapters inside admitted nodes
```

The qualification gate deliberately separates semantic evidence from timing
telemetry. Correctness is gating; wall-clock ratios are recorded and reviewed,
but are not hard-coded into CI because hosted runner noise is not a stable API.

## Deterministic semantic and structural gate

`test_script_cflow_qualification` records a representative real
Toad pipeline:

```javascript
stream.of(values)
  .map(x => x + 1)
  .map(x => x * 2)
  .count()
```

The stable structural baseline is:

```text
Surface Graph:
  INPUT -> MAP -> MAP
  nodes = 3

Normalized Graph:
  INPUT -> MAP -> MAP

Optimized Graph:
  INPUT -> MAP(fn_chain = 2)
  nodes = 2
  map_nodes_fused = 1
```

The test then proves:

- the CFlow runtime terminal returns the expected result count;
- normalized direct execution and optimized compiled Plan return identical
  values;
- the optimized Plan records both MAP callbacks;
- one compiled Plan can be executed repeatedly without rebuilding AST kernel
  bindings.

## Lifetime / sanitizer gate

Run the CFlow cases with `slate test --preset tests --filter test_script_cflow`.
The lifetime checks include:

- `test_script_cflow_lower`;
- `test_script_cflow_ast_kernel`;
- `test_script_cflow_qualification`;
- `test_script_cflow_runtime`.

Run the same cases with an instrumented Linux preset to check:

- CMeta callable captures;
- AST kernel ownership;
- Graph -> optimized Graph cloning;
- compiled Plan lifetime;
- repeated Plan results;
- teardown ordering between Plan, Graph, kernel binding and Toad context.

## Performance telemetry

Run `slate test --preset benchmarks --label benchmark --filter bench_script_cflow`
to record the measurements and result checks.

For the same parsed `filter -> map -> count` AST the benchmark records two
paths.

1. `current_runtime` includes admission, lowering, binding, and Plan compilation
   on each call.
2. `cached_plan` lowers, binds, and compiles once, then repeatedly executes the
   compiled CFlow Plan.

The benchmark covers:

- 16 elements — fixed lowering/compilation overhead dominates;
- 4,096 elements — medium in-memory pipeline;
- 8,192 elements — large in-memory pipeline;
- 4,096-element MAP + seeded REDUCE;
- 4,096 file lines through the runtime text pipeline.

Each run emits machine-readable lines.

```text
CFLOW_BENCH scenario=... elements=... path=... us_per_eval=... iterations=...
CFLOW_PLAN  scenario=... elements=... graph_nodes=... instructions=...
            map_callbacks=... runtime_over_cached=...
CFLOW_FILE_BASELINE scenario=... source_lines=... path=current_runtime us_per_eval=... iterations=...
```

These numbers are telemetry, not a brittle hosted-runner pass/fail threshold.
A material regression must be explained before changing the documented
baseline.

## Historical performance baseline

The first green qualification telemetry is GitHub Actions run #169 on
2026-09-29 (Ubuntu 24.04 hosted runner). The historical results include the
removed Engine evaluator and predate the AST kernel backend. Correctness and
graph structure are the release gates.

```text
CFLOW_BENCH scenario=filter_map_count elements=16 path=legacy_eager us_per_eval=62.927 iterations=300
CFLOW_BENCH scenario=filter_map_count elements=16 path=current_runtime us_per_eval=1481.500 iterations=12
CFLOW_BENCH scenario=filter_map_count elements=16 path=cached_plan us_per_eval=0.415 iterations=2000
CFLOW_PLAN scenario=filter_map_count elements=16 graph_nodes=3 instructions=2 map_callbacks=1 inference_queries=2 runtime_over_cached=3565.584 legacy_over_cached=151.448

CFLOW_BENCH scenario=filter_map_count elements=4096 path=legacy_eager us_per_eval=12279.033 iterations=30
CFLOW_BENCH scenario=filter_map_count elements=4096 path=current_runtime us_per_eval=1613.167 iterations=6
CFLOW_BENCH scenario=filter_map_count elements=4096 path=cached_plan us_per_eval=76.644 iterations=160
CFLOW_PLAN scenario=filter_map_count elements=4096 graph_nodes=3 instructions=2 map_callbacks=1 inference_queries=2 runtime_over_cached=21.048 legacy_over_cached=160.209

CFLOW_BENCH scenario=filter_map_count elements=8192 path=legacy_eager us_per_eval=24993.188 iterations=16
CFLOW_BENCH scenario=filter_map_count elements=8192 path=current_runtime us_per_eval=1730.750 iterations=4
CFLOW_BENCH scenario=filter_map_count elements=8192 path=cached_plan us_per_eval=153.483 iterations=120
CFLOW_PLAN scenario=filter_map_count elements=8192 graph_nodes=3 instructions=2 map_callbacks=1 inference_queries=2 runtime_over_cached=11.276 legacy_over_cached=162.840

CFLOW_BENCH scenario=map_reduce elements=4096 path=legacy_eager us_per_eval=18845.650 iterations=20
CFLOW_BENCH scenario=map_reduce elements=4096 path=current_runtime us_per_eval=1581.000 iterations=6
CFLOW_BENCH scenario=map_reduce elements=4096 path=cached_plan us_per_eval=111.850 iterations=120
CFLOW_PLAN scenario=map_reduce elements=4096 graph_nodes=3 instructions=2 map_callbacks=1 runtime_over_cached=14.135 legacy_over_cached=168.490

CFLOW_FILE_BASELINE scenario=read_file_lines_count source_lines=4096 path=legacy_eager us_per_eval=1786.375 iterations=8
CFLOW_FILE_BASELINE scenario=read_file_lines_count source_lines=4096 path=current_runtime us_per_eval=97.875 iterations=8 runtime_over_legacy=0.055
```

The baseline demonstrates the intended separation: one-shot runtime cutover
includes lowering/binding/Plan construction, while cached Plan execution
measures reuse of already-bound kernels. The file/text case remains an eager
ordering baseline and is not evidence for reactive/backpressure semantics.

## Admission and failure policy

CFlow admits supported shapes before evaluating text inputs and executing
callbacks. Once admitted, lowering, kernel, Plan, and execution failures
propagate directly. The Engine dispatches registered provider methods and raises
an error for unsupported built-in pipelines.

## File/text baseline before Reactive work

Current file/text migration remains eager by design. Verified paths such as:

```javascript
stream.text(io.read_file(path)).lines().count()
stream.text(io.read_file(path)).lines().filter(...).toList()
```

perform file I/O and source materialization before synchronous CFlow Plan
execution. Reactive/backpressure migration is a separate opt-in phase and must
not use this benchmark gate as permission to silently change file ordering,
ownership or error semantics.
