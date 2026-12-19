#ifndef TOAD_SCRIPT_CFLOW_RUNTIME_H
#define TOAD_SCRIPT_CFLOW_RUNTIME_H

#include <toad/types.h>
#include <toad/script.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum ts_cflow_runtime_status_e {
  TS_CFLOW_RUNTIME_NOT_APPLICABLE = 0,
  TS_CFLOW_RUNTIME_HANDLED = 1,
  TS_CFLOW_RUNTIME_ERROR = -1
} ts_cflow_runtime_status_t;

/*
 * Execute the runtime-owned CFlow stream facade slice.
 *
 * Eligible expressions are numeric in-memory pipelines sourced from vector
 * literals, bound vectors, or homogeneous numeric lists and terminating in
 * reduce/count/collect/toList/toVector. Map-free pipelines collect as
 * vectors and pipelines containing map collect as lists. A shape outside
 * this runtime's admission rules returns NOT_APPLICABLE. Failures after
 * admission return ERROR. A source expression can leave a pending exception
 * in env for the evaluator to propagate.
 *
 * The Phase 2 text seam additionally admits the exact terminal shapes
 * stream.text(expr).lines().count()/collect()/toList() and
 * stream.text(expr).split(sep).count()/collect()/toList(). Source and split
 * separator expressions are evaluated once. The evaluated text stays alive
 * across separator evaluation. Slice descriptors borrow it through synchronous
 * Plan evaluation, and list terminals copy strings into Toad-owned storage
 * before the CFlow result and source text are released.
 * Line splitting preserves CRLF handling and trailing empty lines. Split
 * preserves empty tokens.
 *
 * The typed text callable seam additionally admits:
 * - stream.text(expr).lines().map(line => line.length()).toVector()/toList()/
 *   collect(), with logical LineSlice -> double MAP;
 * - stream.text(expr).lines().filter(line => line.length() > 0)
 *   .count()/collect()/toList(), with logical LineSlice -> bool FILTER while
 *   preserving LineSlice as the Graph output element type.
 *
 * CMeta uses explicit typed-adapter projections (sig remains INVALID).
 * Unsupported string MAP/FILTER shapes are rejected before source evaluation.
 */
ts_cflow_runtime_status_t ts_cflow_runtime_try_scalar_terminal(
    toad_script_ctx_t *ctx, toad_env_t *env, const toad_node_t *expr, toad_value_t *out,
    char *error, size_t error_size);

/*
 * Execute an admitted numeric non-terminal stream pipeline eagerly through
 * CFlow and return a Toad-owned Stream.v1 envelope whose source is the
 * typed materialized result. This is the cross-statement bridge: it carries no
 * AST, AST kernel, Graph, or Plan pointers in the script-visible value.
 *
 * Terminal expressions and pipelines containing REDUCE are not applicable.
 * Failures after admission return ERROR.
 */
ts_cflow_runtime_status_t ts_cflow_runtime_try_materialized_stream(
    toad_script_ctx_t *ctx, toad_env_t *env, const toad_node_t *expr, toad_value_t *out,
    char *error, size_t error_size);

#ifdef __cplusplus
}
#endif

#endif /* TOAD_SCRIPT_CFLOW_RUNTIME_H */
