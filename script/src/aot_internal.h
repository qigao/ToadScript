#ifndef TOAD_SCRIPT_AOT_INTERNAL_H
#define TOAD_SCRIPT_AOT_INTERNAL_H

#include <toad/types.h>
#include <stdio.h>

typedef struct ts_aot_function {
  const char *name;
  size_t arg_count;
} ts_aot_function_t;

typedef struct ts_aot_program {
  const ts_aot_function_t *functions;
  size_t function_count;
} ts_aot_program_t;

/* Validate every admitted node and emit freestanding C for the program.
 * Returns 0 on success, -1 when a node is not portable. */
int ts_aot_emit_c(const ts_aot_program_t *program, const toad_node_t *ast, FILE *out);

#endif /* TOAD_SCRIPT_AOT_INTERNAL_H */
