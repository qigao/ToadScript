#include "tinytest.h"

#include <stdint.h>
#include <string.h>

#include <toad/engine.h>

static toad_node_t *parse_with_err(const char *source, mem_pool_t *arena,
                                   int *err_out, char *msg_buf, size_t msg_len) {
  if (msg_buf && msg_len > 0) msg_buf[0] = '\0';
  return toad_parse_ext(source, strlen(source), arena, err_out, msg_buf, msg_len);
}

suite("Engine Syntax") {
  group("parse lifecycle") {
    it("parses and frees a valid syntax tree without an evaluator") {
      const char *source = "answer = 6 * 7;";
      toad_node_t *root = toad_parse(source, strlen(source));

      check_not_null(root);
      toad_free(root);
    }
  }

  group("lexer precision and fail-fast diagnostics") {
    it("preserves exact 64-bit integer literals beyond double precision") {
      const char *source = "a = 9007199254740993; b = 9223372036854775807; c = -42;";
      toad_node_t *root = toad_parse(source, strlen(source));

      check_not_null(root);
      check((root->type) == (TOAD_NODE_BLOCK));
      check((root->data.block.count) == ((size_t)3u));
      check((root->data.block.statements[0]->data.assignment.value->type) == (TOAD_NODE_INTEGER));
      check((root->data.block.statements[0]->data.assignment.value->data.integer) ==
            (INT64_C(9007199254740993)));
      check((root->data.block.statements[1]->data.assignment.value->type) == (TOAD_NODE_INTEGER));
      check((root->data.block.statements[1]->data.assignment.value->data.integer) ==
            (INT64_C(9223372036854775807)));
      check((root->data.block.statements[2]->data.assignment.value->type) == (TOAD_NODE_INTEGER));
      check((root->data.block.statements[2]->data.assignment.value->data.integer) == (INT64_C(-42)));
      toad_free(root);
    }

    it("rejects integer overflow, float overflow, and leading-zero literals") {
      mem_pool_t arena;
      char err_msg[256];
      int err = 0;

      check((mem_init(&arena, 4096)) == (0));
      check_null(parse_with_err("x = 99999999999999999999;", &arena, &err, err_msg, sizeof(err_msg)));
      check((err) == (1));
      check_not_null(strstr(err_msg, "overflow"));

      err = 0;
      check_null(parse_with_err("x = 1e500;", &arena, &err, err_msg, sizeof(err_msg)));
      check((err) == (1));
      check_not_null(strstr(err_msg, "overflow"));

      err = 0;
      check_null(parse_with_err("x = 0123;", &arena, &err, err_msg, sizeof(err_msg)));
      check((err) == (1));
      check_not_null(strstr(err_msg, "leading-zero"));

      mem_destroy(&arena);
    }

    it("rejects unterminated block comments, strings, and templates and tracks multiline lines") {
      mem_pool_t arena;
      char err_msg[256];
      int err = 0;

      check((mem_init(&arena, 4096)) == (0));

      check_null(parse_with_err("x = 1; /* unclosed comment", &arena, &err, err_msg, sizeof(err_msg)));
      check((err) == (1));
      check_not_null(strstr(err_msg, "Unterminated block comment"));

      err = 0;
      check_null(parse_with_err("x = \"unclosed", &arena, &err, err_msg, sizeof(err_msg)));
      check((err) == (1));
      check_not_null(strstr(err_msg, "Unterminated string"));

      err = 0;
      check_null(parse_with_err("x = `unclosed", &arena, &err, err_msg, sizeof(err_msg)));
      check((err) == (1));
      check_not_null(strstr(err_msg, "Unterminated template"));

      err = 0;
      check_null(parse_with_err("s = \"line1\nline2\nline3\";\n1 + * 2;", &arena, &err, err_msg,
                                sizeof(err_msg)));
      check((err) == (1));
      check_not_null(strstr(err_msg, "line 4"));

      mem_destroy(&arena);
    }
  }

  group("grammar semantics and AST ownership") {
    it("parses optional chaining as a single optional member access and rejects it as l-value") {
      const char *source = "v = a?.b;";
      toad_node_t *root = toad_parse(source, strlen(source));
      toad_node_t *rhs;

      check_not_null(root);
      rhs = root->data.block.statements[0]->data.assignment.value;
      check((rhs->type) == (TOAD_NODE_MEMBER_ACCESS));
      check((rhs->data.member_access.optional) == (1));
      check((strcmp(rhs->data.member_access.member, "b")) == (0));
      toad_free(root);

      mem_pool_t arena;
      char err_msg[256];
      int err = 0;
      check((mem_init(&arena, 4096)) == (0));
      check_null(parse_with_err("a?.b = 1;", &arena, &err, err_msg, sizeof(err_msg)));
      check((err) == (1));
      check_not_null(strstr(err_msg, "Invalid l-value"));
      mem_destroy(&arena);
    }

    it("supports member calls on pipe RHS and consistent pipe precedence below logical OR") {
      const char *source = "r1 = prices |> ta.sma(14) |> ta.rsi(14); r2 = a || b |> f();";
      toad_node_t *root = toad_parse(source, strlen(source));
      toad_node_t *r1;
      toad_node_t *r2;

      check_not_null(root);
      check((root->data.block.count) == ((size_t)2u));

      r1 = root->data.block.statements[0]->data.assignment.value;
      check((r1->type) == (TOAD_NODE_MEMBER_CALL));
      check((strcmp(r1->data.member_call.method, "rsi")) == (0));
      check((r1->data.member_call.arg_count) == ((size_t)2u));
      check((r1->data.member_call.args[0]->type) == (TOAD_NODE_MEMBER_CALL));

      r2 = root->data.block.statements[1]->data.assignment.value;
      check((r2->type) == (TOAD_NODE_FUNCTION_CALL));
      check((strcmp(r2->data.function.name, "f")) == (0));
      check((r2->data.function.arg_count) == ((size_t)1u));
      check((r2->data.function.args[0]->type) == (TOAD_NODE_BINARY_OP));
      toad_free(root);
    }

    it("parses bare map literals, string map keys, bare return, empty for, for-var-in, and member +=") {
      const char *source =
          "cfg = {timeout: 5000, \"content-type\": \"json\"};"
          "s = struct{a: 1};"
          "func f(obj) { obj.x += 1; for (;;) { break; } for (var item in [1, 2]) { return; } }";
      toad_node_t *root = toad_parse(source, strlen(source));

      check_not_null(root);
      check((root->data.block.count) == ((size_t)3u));
      check((root->data.block.statements[0]->data.assignment.value->type) == (TOAD_NODE_MAP_LITERAL));
      check((strcmp(root->data.block.statements[0]->data.assignment.value->data.map_literal.keys[1],
                    "content-type")) == (0));
      check((root->data.block.statements[1]->data.assignment.value->type) == (TOAD_NODE_MAP_LITERAL));
      toad_free(root);
    }

    it("rejects duplicate and conflicting OOP modifiers") {
      mem_pool_t arena;
      char err_msg[256];
      int err = 0;

      check((mem_init(&arena, 4096)) == (0));
      check_null(parse_with_err("class C { public private x; }", &arena, &err, err_msg, sizeof(err_msg)));
      check((err) == (1));
      check_not_null(strstr(err_msg, "modifier"));

      err = 0;
      check_null(parse_with_err("class C { static static x; }", &arena, &err, err_msg, sizeof(err_msg)));
      check((err) == (1));
      check_not_null(strstr(err_msg, "static"));

      err = 0;
      check_null(parse_with_err("class C { final final f() {} }", &arena, &err, err_msg, sizeof(err_msg)));
      check((err) == (1));
      check_not_null(strstr(err_msg, "final"));

      mem_destroy(&arena);
    }

    it("deep copies OOP and map-spread AST nodes across independent arenas") {
      const char *source =
          "class Box extends Base {"
          "  private x = 1;"
          "  constructor(v) { super(v); this.x = v; }"
          "  make(m) { var c = map{a: 1, ...m}; return new Box(c.a); }"
          "}";
      toad_node_t *src = toad_parse(source, strlen(source));
      mem_pool_t dest_arena;
      toad_node_t *copy;

      check_not_null(src);
      check((mem_init(&dest_arena, 4096)) == (0));
      copy = toad_node_copy(src, &dest_arena);
      check_not_null(copy);

      size_t src_count = toad_node_count(src);
      size_t src_depth = toad_node_depth(src);
      toad_free(src);

      check((toad_node_count(copy)) == (src_count));
      check((toad_node_depth(copy)) == (src_depth));
      check((copy->data.block.statements[0]->type) == (TOAD_NODE_CLASS_DEF));
      check((strcmp(copy->data.block.statements[0]->data.class_def.name, "Box")) == (0));
      check((strcmp(copy->data.block.statements[0]->data.class_def.parent_name, "Base")) == (0));
      check((copy->data.block.statements[0]->data.class_def.method_count) == ((size_t)3u));
      mem_destroy(&dest_arena);
    }

    it("folds tiny non-zero floats consistently under logical NOT and AND") {
      const char *source = "a = !1e-10; b = 1e-10 && 1.0;";
      toad_node_t *root = toad_parse(source, strlen(source));

      check_not_null(root);
      check((root->data.block.statements[0]->data.assignment.value->type) == (TOAD_NODE_NUMBER));
      check((root->data.block.statements[0]->data.assignment.value->data.number) == (0.0));
      check((root->data.block.statements[1]->data.assignment.value->type) == (TOAD_NODE_NUMBER));
      check((root->data.block.statements[1]->data.assignment.value->data.number) == (1.0));
      toad_free(root);
    }
  }
}
