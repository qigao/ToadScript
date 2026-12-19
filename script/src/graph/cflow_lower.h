#ifndef TOAD_SCRIPT_CFLOW_LOWER_H
#define TOAD_SCRIPT_CFLOW_LOWER_H

#include <toad/types.h>
#include "cflow_ast_kernel.h"
#include <cflow/graph.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct ts_cflow_lowered_pipeline {
  cflow_graph graph;
  const toad_node_t *source_expr;
  const toad_node_t *reduce_seed_expr;
  ts_cflow_ast_kernel_binding_t *kernel_bindings;
  size_t kernel_binding_count;
  size_t kernel_binding_capacity;
  bool has_reduce_seed;
  bool executable;
  /* Distinguish incompatible annotations from a shape owned by a provider. */
  bool invalid_contract;
} ts_cflow_lowered_pipeline_t;

/* A scoped receiver named "stream" takes precedence over the namespace. */
bool ts_cflow_is_stream_namespace(toad_env_t *env, const toad_node_t *receiver);

/*
 * Lower the first graphable Toad pipeline slice into a CFlow Surface
 * Graph. Pipe syntax is already normalized by the parser into nested function
 * calls, so this pass recognizes:
 *
 *   filter(source, fn)
 *   map(previous, fn)
 *   reduce(previous, seed, fn)
 *
 * The analysis path retains Toad's explicit reduce seed AST for
 * diagnostics. Executable lowering binds AST callables and materializes a
 * literal numeric reduce seed through CFlow's canonical seeded fold.
 */
bool ts_cflow_lower_pipeline(const toad_node_t *expr,
                             ts_cflow_lowered_pipeline_t *out,
                             const char **error);

/*
 * Runtime graphability analysis uses the current Toad context only to
 * resolve a variable source's concrete collection shape. It does not bind AST
 * kernels or execute the graph. This keeps runtime type admission explicit
 * without treating toad_node_t.inferred_type as semantic authority.
 */
bool ts_cflow_lower_pipeline_runtime_analysis(
    toad_script_ctx_t *runtime_ctx, toad_env_t *env, const toad_node_t *expr,
    ts_cflow_lowered_pipeline_t *out, const char **error);

/*
 * Lower the same graphable slice while binding every supported script lambda
 * to a Toad-owned AST kernel. MAP/FILTER are unary kernels; REDUCE is a
 * binary kernel and uses CFlow's owned typed seed. The first executable reduce
 * slice accepts numeric literal seeds (including unary +/-) and rejects dynamic
 * seed expressions explicitly. This API never falls back to analysis-only
 * callables.
 */
bool ts_cflow_lower_pipeline_executable(toad_script_ctx_t *runtime_ctx, toad_env_t *env,
                                        const toad_node_t *expr,
                                        ts_cflow_lowered_pipeline_t *out,
                                        const char **error);

void ts_cflow_lowered_pipeline_destroy(ts_cflow_lowered_pipeline_t *pipeline);

#ifdef __cplusplus
}
#endif

#endif /* TOAD_SCRIPT_CFLOW_LOWER_H */
