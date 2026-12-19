/* Admission and emission entry for standalone numeric WebAssembly modules. */

#include "internal.h"
#include "aot_internal.h"
#include "file/fs.h"
#include <toad/engine.h>
#include <toad/detail/evaluation.h>
#include <toad/grammar.h>
#include <stdlib.h>
#include <string.h>

enum { TS_AOT_MAX_ARGS = 16, TS_AOT_MAX_DEPTH = 256 };

typedef struct {
  const char *name;
  int constant;
} ts_aot_local_t;

typedef struct {
  ts_aot_local_t *items;
  size_t count;
  size_t capacity;
} ts_aot_locals_t;

static const ts_aot_local_t *ts_aot_local(const ts_aot_locals_t *locals, const char *name) {
  for (size_t i = 0; i < locals->count; ++i)
    if (strcmp(locals->items[i].name, name) == 0) return &locals->items[i];
  return NULL;
}

static int ts_aot_numeric_type(const toad_type_t *type) {
  return !type || (type->kind == TOAD_TYPE_NAME && type->name &&
                   (!strcmp(type->name, "number") || !strcmp(type->name, "float")));
}

static int ts_aot_reject(toad_script_ctx_t *ctx, const toad_node_t *node,
                         const char *reason) {
  ctx->error_code = TOAD_SCRIPT_ERROR_JIT;
  snprintf(ctx->error_msg, sizeof(ctx->error_msg), "C AOT at line %d, column %d: %s",
           node ? node->line : 0, node ? node->column : 0, reason);
  return 0;
}

static const ts_aot_function_t *ts_aot_find_function(const ts_aot_program_t *program,
                                                     const char *name) {
  if (!program || !name) return NULL;
  for (size_t i = 0; i < program->function_count; ++i)
    if (program->functions[i].name && strcmp(program->functions[i].name, name) == 0)
      return &program->functions[i];
  return NULL;
}

static int ts_aot_check_expr(toad_script_ctx_t *ctx, const ts_aot_locals_t *locals,
                             const ts_aot_program_t *program, const toad_node_t *node,
                             unsigned depth) {
  if (depth >= TS_AOT_MAX_DEPTH)
    return ts_aot_reject(ctx, node, "expression nesting limit exceeded");

  switch (node->type) {
  case TOAD_NODE_NUMBER:
  case TOAD_NODE_INTEGER:
    return 1;
  case TOAD_NODE_VARIABLE:
    return ts_aot_local(locals, node->data.variable.name) ||
           ts_aot_reject(ctx, node, "expected a parameter or an initialized numeric local");
  case TOAD_NODE_FUNCTION_CALL: {
    const char *name = node->data.function.name;
    const ts_aot_function_t *callee = name ? ts_aot_find_function(program, name) : NULL;
    if (!callee || node->type_args || ts_aot_local(locals, name) ||
        callee->arg_count != node->data.function.arg_count)
      return ts_aot_reject(ctx, node,
                           "expected a call to an earlier numeric function with matching arity");
    for (size_t i = 0; i < callee->arg_count; ++i)
      if (!ts_aot_check_expr(ctx, locals, program, node->data.function.args[i], depth + 1))
        return 0;
    return 1;
  }
  case TOAD_NODE_BINARY_OP: {
    const toad_node_t *left = node->data.binary.left;
    const toad_node_t *right = node->data.binary.right;
    int op = node->data.binary.op;
    if (!left) {
      if (op == toad_TOKEN_PLUS || op == toad_TOKEN_MINUS || op == toad_TOKEN_NOT)
        return ts_aot_check_expr(ctx, locals, program, right, depth + 1);
      break;
    }
    switch (op) {
    case toad_TOKEN_PLUS: case toad_TOKEN_MINUS: case toad_TOKEN_MULTIPLY:
    case toad_TOKEN_DIVIDE: case toad_TOKEN_MOD: case toad_TOKEN_POWER:
    case toad_TOKEN_STRICT_EQ: case toad_TOKEN_STRICT_NE:
    case toad_TOKEN_EQ: case toad_TOKEN_NE: case toad_TOKEN_LT: case toad_TOKEN_LE:
    case toad_TOKEN_GT: case toad_TOKEN_GE: case toad_TOKEN_AND: case toad_TOKEN_OR:
      return ts_aot_check_expr(ctx, locals, program, left, depth + 1) &&
             ts_aot_check_expr(ctx, locals, program, right, depth + 1);
    default:
      break;
    }
    break;
  }
  default:
    break;
  }
  return ts_aot_reject(ctx, node, "unsupported numeric expression");
}

static int ts_aot_check_stmt(toad_script_ctx_t *ctx, ts_aot_locals_t *locals,
                             const ts_aot_program_t *program, const toad_node_t *node,
                             unsigned depth) {
  if (!node) return 1;
  if (depth >= TS_AOT_MAX_DEPTH)
    return ts_aot_reject(ctx, node, "statement nesting limit exceeded");
  switch (node->type) {
  case TOAD_NODE_CONSTANT_DECL:
  case TOAD_NODE_ASSIGNMENT: {
    if (toad_conditional_update(node->update))
      return ts_aot_reject(ctx, node, "conditional assignment requires the AST runtime");
    int constant = node->type == TOAD_NODE_CONSTANT_DECL;
    int lexical = constant || node->data.assignment.declaration == toad_TOKEN_LET;
    const char *name = node->data.assignment.name;
    if (lexical && depth != 0)
      return ts_aot_reject(ctx, node, "initialize lexical locals in the outer function body");
    if (node->optional_parameter || !ts_aot_numeric_type(node->annotation))
      return ts_aot_reject(ctx, node, "expected an initialized numeric local");
    const ts_aot_local_t *existing = ts_aot_local(locals, name);
    if (existing && existing->constant)
      return ts_aot_reject(ctx, node, "cannot reassign a numeric constant");
    if (existing && lexical)
      return ts_aot_reject(ctx, node, "cannot redeclare a numeric local");
    if (!ts_aot_check_expr(ctx, locals, program, node->data.assignment.value, depth + 1))
      return 0;
    if (existing) return 1;
    if (depth != 0)
      return ts_aot_reject(ctx, node, "initialize new locals in the outer function body");
    if (locals->count >= locals->capacity)
      return ts_aot_reject(ctx, node, "too many local bindings");
    locals->items[locals->count++] = (ts_aot_local_t){name, constant};
    return 1;
  }
  case TOAD_NODE_BLOCK:
    for (size_t i = 0; i < node->data.block.count; ++i)
      if (!ts_aot_check_stmt(ctx, locals, program, node->data.block.statements[i], depth + 1))
        return 0;
    return 1;
  case TOAD_NODE_IF:
    return ts_aot_check_expr(ctx, locals, program, node->data.if_stmt.condition, depth + 1) &&
           ts_aot_check_stmt(ctx, locals, program, node->data.if_stmt.if_branch, depth + 1) &&
           ts_aot_check_stmt(ctx, locals, program, node->data.if_stmt.else_branch, depth + 1);
  case TOAD_NODE_WHILE:
    return ts_aot_check_expr(ctx, locals, program, node->data.while_loop.condition, depth + 1) &&
           ts_aot_check_stmt(ctx, locals, program, node->data.while_loop.body, depth + 1);
  case TOAD_NODE_DO_WHILE:
    return ts_aot_check_expr(ctx, locals, program, node->data.do_while.condition, depth + 1) &&
           ts_aot_check_stmt(ctx, locals, program, node->data.do_while.body, depth + 1);
  case TOAD_NODE_FOR:
    return ts_aot_check_stmt(ctx, locals, program, node->data.for_loop.init, depth + 1) &&
           (!node->data.for_loop.condition ||
            ts_aot_check_expr(ctx, locals, program, node->data.for_loop.condition, depth + 1)) &&
           ts_aot_check_stmt(ctx, locals, program, node->data.for_loop.post, depth + 1) &&
           ts_aot_check_stmt(ctx, locals, program, node->data.for_loop.body, depth + 1);
  case TOAD_NODE_FLOW:
    if (node->data.flow.type != toad_TOKEN_RETURN && node->data.flow.value)
      return ts_aot_reject(ctx, node, "labelled jumps require the native runtime");
    if (node->data.flow.type != toad_TOKEN_RETURN &&
        node->data.flow.type != toad_TOKEN_BREAK &&
        node->data.flow.type != toad_TOKEN_CONTINUE)
      return ts_aot_reject(ctx, node, "unsupported control flow");
    return !node->data.flow.value ||
           ts_aot_check_expr(ctx, locals, program, node->data.flow.value, depth + 1);
  case TOAD_NODE_BINARY_OP:
    switch (node->data.binary.op) {
    case toad_TOKEN_ASSIGN_ADD: case toad_TOKEN_ASSIGN_SUB:
    case toad_TOKEN_ASSIGN_MUL: case toad_TOKEN_ASSIGN_DIV:
      if (!node->data.binary.left || node->data.binary.left->type != TOAD_NODE_VARIABLE ||
          !ts_aot_check_expr(ctx, locals, program, node->data.binary.left, depth + 1))
        return ts_aot_reject(ctx, node, "expected an initialized numeric assignment target");
      return ts_aot_check_expr(ctx, locals, program, node->data.binary.right, depth + 1);
    default:
      break;
    }
    /* A standalone numeric expression has the same lowering as a return value. */
    return ts_aot_check_expr(ctx, locals, program, node, depth);
  default:
    return ts_aot_check_expr(ctx, locals, program, node, depth);
  }
}

static int ts_aot_check_function(toad_script_ctx_t *ctx, const ts_aot_program_t *program,
                                 const toad_node_t *node) {
  const toad_node_t *body = node->data.func_def.body;
  size_t argc = node->data.func_def.arg_count;
  if (argc > TS_AOT_MAX_ARGS)
    return ts_aot_reject(ctx, node, "at most 16 numeric parameters are supported");
  if (toad_async_wrapper(body))
    return ts_aot_reject(ctx, node, "async functions require the native runtime");
  if (body && body->type_args)
    return ts_aot_reject(ctx, node, "generic functions require the native runtime");
  if (body && !ts_aot_numeric_type(body->annotation))
    return ts_aot_reject(ctx, node, "expected a numeric result");

  size_t statements = body && body->type == TOAD_NODE_BLOCK ? body->data.block.count : 1;
  if (statements > SIZE_MAX / sizeof(ts_aot_local_t) - TS_AOT_MAX_ARGS)
    return ts_aot_reject(ctx, node, "too many local bindings");
  ts_aot_locals_t locals = {0};
  locals.capacity = statements + argc;
  locals.items = malloc(locals.capacity * sizeof(*locals.items));
  if (!locals.items && locals.capacity != 0)
    return ts_aot_reject(ctx, node, "out of memory tracking numeric locals");

  int ok = 1;
  for (size_t i = 0; i < argc && ok; ++i) {
    const toad_node_t *param = node->data.func_def.arg_params[i];
    if (!param || param->type != TOAD_NODE_VARIABLE || param->optional_parameter ||
        !ts_aot_numeric_type(param->annotation)) {
      ok = ts_aot_reject(ctx, node, "expected a plain numeric parameter");
    } else {
      locals.items[locals.count++] = (ts_aot_local_t){param->data.variable.name, 0};
    }
  }
  for (size_t i = 0; i < statements && ok; ++i) {
    const toad_node_t *stmt = body->type == TOAD_NODE_BLOCK
                                  ? body->data.block.statements[i]
                                  : body;
    ok = ts_aot_check_stmt(ctx, &locals, program, stmt, 0);
  }
  free(locals.items);
  return ok;
}

static int ts_aot_admit(toad_script_ctx_t *ctx, const toad_node_t *ast,
                        ts_aot_function_t *functions, size_t *function_count) {
  if (!ast || ast->type != TOAD_NODE_BLOCK || ast->data.block.count == 0)
    return ts_aot_reject(ctx, ast, "expected at least one named numeric function");
  ts_aot_program_t program = {functions, 0};
  for (size_t i = 0; i < ast->data.block.count; ++i) {
    const toad_node_t *node = ast->data.block.statements[i];
    if (!node || node->type != TOAD_NODE_FUNCTION_DEFINITION)
      return ts_aot_reject(ctx, node,
                           "only named numeric functions are allowed at module scope");
    const char *name = node->data.func_def.name;
    if (!name) return ts_aot_reject(ctx, node, "expected a named numeric function");
    if (ts_aot_find_function(&program, name))
      return ts_aot_reject(ctx, node, "duplicate function name");
    if (!ts_aot_check_function(ctx, &program, node)) return 0;
    functions[program.function_count].name = name;
    functions[program.function_count].arg_count = node->data.func_def.arg_count;
    program.function_count++;
  }
  *function_count = program.function_count;
  return 1;
}

static int ts_aot_emit_stream(ts_aot_program_t *program, const toad_node_t *ast,
                              toad_script_ctx_t *ctx, FILE *output) {
  FILE *staging = tmpfile();
  char buffer[4096];
  size_t n = 0;
  int rc = -1;
  if (!staging) {
    ctx->error_code = TOAD_SCRIPT_ERROR_IO;
    snprintf(ctx->error_msg, sizeof(ctx->error_msg), "C AOT: cannot create staging stream");
    return -1;
  }
  if (ts_aot_emit_c(program, ast, staging) == 0 && fflush(staging) == 0 &&
      !ferror(staging)) {
    rewind(staging);
    while ((n = fread(buffer, 1, sizeof(buffer), staging)) > 0) {
      if (fwrite(buffer, 1, n, output) != n) break;
    }
    if (n == 0 && !ferror(staging) && fflush(output) == 0 && !ferror(output)) rc = 0;
  }
  if (rc != 0 && ctx->error_msg[0] == '\0') {
    ctx->error_code = TOAD_SCRIPT_ERROR_IO;
    snprintf(ctx->error_msg, sizeof(ctx->error_msg), "C AOT: cannot write generated C");
  }
  fclose(staging);
  return rc;
}

static int ts_aot_emit_source(toad_script_ctx_t *ctx, const char *source, FILE *output) {
  toad_node_t *ast = toad_script_parse_with_error(ctx, source);
  int rc = -1;
  if (!ast) return -1;
  if (toad_validate(ast, &ctx->env, ctx->error_msg, sizeof(ctx->error_msg)) != 0) {
    ctx->error_code = TOAD_SCRIPT_ERROR_VALIDATE;
    goto done;
  }
  size_t capacity = ast->type == TOAD_NODE_BLOCK ? ast->data.block.count : 0;
  ts_aot_function_t *functions =
      capacity ? (ts_aot_function_t *)calloc(capacity, sizeof(*functions)) : NULL;
  if (capacity && !functions) {
    ctx->error_code = TOAD_SCRIPT_ERROR_OOM;
    snprintf(ctx->error_msg, sizeof(ctx->error_msg), "C AOT: out of memory");
    goto done;
  }
  ts_aot_program_t program = {functions, 0};
  if (ts_aot_admit(ctx, ast, functions, &program.function_count))
    rc = ts_aot_emit_stream(&program, ast, ctx, output);
  free(functions);
done:
  toad_free(ast);
  return rc;
}

TOAD_SCRIPT_C_API int toad_script_emit_c_file(toad_script_ctx_t *ctx, const char *filename,
                                              FILE *output) {
  if (!ctx) return -1;
  ts_env_lock(ctx);
  fs_buf_t file;
  char *source = NULL;
  int rc = -1;
  if (!filename || !output) {
    ctx->error_code = TOAD_SCRIPT_ERROR_ARGUMENT;
    snprintf(ctx->error_msg, sizeof(ctx->error_msg),
             "C AOT: expected a filename and output stream");
    goto done;
  }
  if (fs_read_file(filename, &file) != 0) {
    ctx->error_code = TOAD_SCRIPT_ERROR_IO;
    snprintf(ctx->error_msg, sizeof(ctx->error_msg), "C AOT: cannot read '%s'", filename);
    goto done;
  }
  if (file.len == SIZE_MAX || (file.len && memchr(file.base, '\0', file.len))) {
    ctx->error_code = TOAD_SCRIPT_ERROR_ARGUMENT;
    snprintf(ctx->error_msg, sizeof(ctx->error_msg),
             "C AOT: invalid source file size or embedded NUL");
  } else {
    source = malloc(file.len + 1);
    if (source) {
      if (file.len) memcpy(source, file.base, file.len);
      source[file.len] = '\0';
    } else {
      ctx->error_code = TOAD_SCRIPT_ERROR_OOM;
      snprintf(ctx->error_msg, sizeof(ctx->error_msg), "C AOT: out of memory reading source");
    }
  }
  fs_buf_free(&file);
  if (source) {
    rc = ts_aot_emit_source(ctx, source, output);
    free(source);
  }
done:
  ts_env_unlock(ctx);
  return rc;
}



