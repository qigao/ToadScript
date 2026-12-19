#include "tinytest.h"

#include <stdint.h>
#include <string.h>

#include <toad/engine.h>
#include <toad/grammar.h>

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
    it("accepts a prefix chain at the nesting boundary and folds inside out") {
      char source[513];
      memset(source, '!', sizeof(source) - 2);
      source[sizeof(source) - 2] = '1';
      source[sizeof(source) - 1] = '\0';
      toad_node_t *root = toad_parse(source, strlen(source));
      check_not_null(root);
      toad_free(root);

      const char *mixed = "-!0.0;";
      root = toad_parse(mixed, strlen(mixed));
      check_not_null(root);
      if (root) {
        toad_node_t *expr = root->type == TOAD_NODE_BLOCK ? root->data.block.statements[0] : root;
        check_equal(expr->type, TOAD_NODE_NUMBER);
        check_equal(expr->data.number, -1.0);
      }
      toad_free(root);
    }

    it("rejects excessive recursive expression nesting") {
      char source[702];
      memset(source, '!', sizeof(source) - 2);
      source[sizeof(source) - 2] = '1';
      source[sizeof(source) - 1] = '\0';
      mem_pool_t arena;
      char message[256];
      int error = 0;
      check((mem_init(&arena, 4096)) == (0));
      check_null(parse_with_err(source, &arena, &error, message, sizeof(message)));
      check((error) == (1));
      check_not_null(strstr(message, "Parser nesting limit"));
      mem_destroy(&arena);
    }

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
    it("treats contextual names as identifiers outside their grammar positions") {
      const char *source =
          "var map = map{amount: 4};"
          "var struct = map{amount: 2};"
          "function async(map, struct) { return map.amount + struct.amount; }"
          "async function read() { return await async(map, struct); }";
      toad_node_t *root = toad_parse(source, strlen(source));
      check_not_null(root);
      check((root->data.block.count) == ((size_t)4));
      check(strcmp(root->data.block.statements[0]->data.assignment.name, "map") == 0);
      check(strcmp(root->data.block.statements[1]->data.assignment.name, "struct") == 0);
      check(strcmp(root->data.block.statements[2]->data.func_def.name, "async") == 0);
      toad_node_t *submit = root->data.block.statements[3]->data.func_def.body
                            ->data.block.statements[0]->data.flow.value;
      check_equal(submit->data.function.name, TOAD_ASYNC_SUBMIT_NAME);
      toad_node_t *body = submit->data.function.args[0]->data.func_def.body;
      toad_node_t *flow = body->data.block.statements[0];
      check(strcmp(flow->data.flow.value->data.function.name, "await") == 0);
      toad_free(root);
    }

    it("does not recognize removed syntax aliases") {
      mem_pool_t arena;
      char err_msg[256];
      int err = 0;
      check((mem_init(&arena, 4096)) == (0));
      check_null(parse_with_err("var nil = 1;", &arena, &err, err_msg, sizeof(err_msg)));
      check((err) == (1));
      check(strstr(err_msg, "use 'null'") != NULL);
      mem_destroy(&arena);

      check((mem_init(&arena, 4096)) == (0));
      err = 0;
      check_null(parse_with_err("if (a) { x; } elif (b) { y; }", &arena, &err, err_msg,
                               sizeof(err_msg)));
      check((err) == (1));
      check(strstr(err_msg, "use 'else if'") != NULL);
      mem_destroy(&arena);

      check((mem_init(&arena, 4096)) == (0));
      err = 0;
      check_null(parse_with_err("x = 1 <> 2;", &arena, &err, err_msg, sizeof(err_msg)));
      check((err) == (1));
      check(strstr(err_msg, "use '!='") != NULL);
      mem_destroy(&arena);

      check((mem_init(&arena, 4096)) == (0));
      err = 0;
      check_null(parse_with_err("x = struct{a: 1};", &arena, &err, err_msg, sizeof(err_msg)));
      check((err) == (1));
      check(strstr(err_msg, "use 'map{...}'") != NULL);
      mem_destroy(&arena);

    }

    it("rejects the removed function keyword spelling in every function form") {
      const char *sources[] = {
          "func named() { return 1; }",
          "callback = func() { return 1; };",
          "async func read() { return 1; }",
          "callback = async func() { return 1; };",
      };
      mem_pool_t arena;
      check_equal(mem_init(&arena, 4096), 0);
      for (size_t i = 0; i < sizeof(sources) / sizeof(sources[0]); ++i) {
        char message[256];
        int error = 0;
        check_null(parse_with_err(sources[i], &arena, &error, message, sizeof(message)));
        check_equal(error, 1);
        check_contains(message, "use 'function'");
      }
      mem_destroy(&arena);
    }

    it("preserves right associativity of power and assignment") {
      const char *source = "a = b = 2 ^ 3 ^ 2;";
      toad_node_t *root = toad_parse(source, strlen(source));
      check_not_null(root);
      toad_node_t *inner = root->data.block.statements[0]->data.assignment.value;
      check((inner->type) == (TOAD_NODE_ASSIGNMENT));
      check(strcmp(inner->data.assignment.name, "b") == 0);
      toad_node_t *power = inner->data.assignment.value;
      check((power->type) == (TOAD_NODE_BINARY_OP));
      check((power->data.binary.op) == (toad_TOKEN_POWER));
      check((power->data.binary.left->data.integer) == (INT64_C(2)));
      check((power->data.binary.right->type) == (TOAD_NODE_BINARY_OP));
      check((power->data.binary.right->data.binary.op) == (toad_TOKEN_POWER));
      toad_free(root);
    }

    it("keeps an else-if chain as nested conditionals") {
      const char *source = "if (a) { x; } else if (b) { y; } else { z; }";
      toad_node_t *root = toad_parse(source, strlen(source));
      check_not_null(root);
      toad_node_t *condition = root->data.block.statements[0];
      check((condition->type) == (TOAD_NODE_IF));
      check((condition->data.if_stmt.else_branch->type) == (TOAD_NODE_IF));
      toad_free(root);
    }

    it("copies label distances without retaining source text or the active parser stack") {
      const char *source = "outer:again:while(x){for(let i=0;i<3;i++){while(y){"
                           "continue outer;}break again;}break outer;}";
      toad_node_t *root = toad_parse(source, strlen(source));
      check_not_null(root);
      mem_pool_t arena;
      check_equal(mem_init(&arena, 4096), 0);
      toad_node_t *copy = toad_node_copy(root, &arena);
      toad_free(root);
      check_not_null(copy);
      toad_node_t *loop = copy->data.block.statements[0];
      check_equal(loop->type, TOAD_NODE_WHILE);
      toad_node_t *body = loop->data.while_loop.body;
      check_equal(body->data.block.count, (size_t)2);
      toad_node_t *inner = body->data.block.statements[0];
      check_equal(inner->type, TOAD_NODE_FOR);
      toad_node_t *mid = inner->data.for_loop.body;
      check_equal(mid->data.block.count, (size_t)2);
      toad_node_t *nested = mid->data.block.statements[0];
      check_equal(nested->type, TOAD_NODE_WHILE);
      toad_node_t *jumps[] = {body->data.block.statements[1], mid->data.block.statements[1],
                              nested->data.while_loop.body->data.block.statements[0]};
      for (int i = 0; i < 3; ++i) {
        check_equal(jumps[i]->type, TOAD_NODE_FLOW);
        toad_node_t *distance = jumps[i]->data.flow.value;
        check_not_null(distance);
        check_equal(distance->type, TOAD_NODE_INTEGER);
        check_equal(distance->data.integer, (int64_t)i);
      }
      mem_destroy(&arena);
    }

    it("copies the tested parameter and type independently of the parsed predicate") {
      const char *source = "function word(prefix:string, value:string|number):value is string{"
                           "return typeof value=='string';}let []='';let {}={};";
      toad_node_t *root = toad_parse(source, strlen(source));
      check_not_null(root);
      mem_pool_t arena;
      check_equal(mem_init(&arena, 4096), 0);
      toad_node_t *copy = toad_node_copy(root, &arena);
      toad_free(root);
      check_not_null(copy);
      check_equal(copy->data.block.count, (size_t)3);
      toad_type_t *test = copy->data.block.statements[0]->data.func_def.body->annotation;
      check_equal(test->name, "boolean");
      check_equal(test->children->name, "string");
      check_equal(test->result->key, "value");
      check_equal(test->result->literal.integer, INT64_C(1));
      toad_node_t *array = copy->data.block.statements[1]->data.destructuring.targets;
      toad_node_t *object = copy->data.block.statements[2]->data.destructuring.targets;
      check_equal(array->type, TOAD_NODE_VECTOR);
      check_equal(array->data.vector.count, (size_t)0);
      check_equal(object->type, TOAD_NODE_MAP_LITERAL);
      check_equal(object->data.map_literal.count, (size_t)0);
      mem_destroy(&arena);
    }

    it("preserves async generator bodies and awaited iteration in an independent AST") {
      const char *source = "async function* rows<T>(v:T):AsyncGenerator<T>{yield v;}"
                           "for await(const x of rows(42)){answer=x;}";
      toad_node_t *root = toad_parse(source, strlen(source));
      check_not_null(root);
      mem_pool_t arena;
      check_equal(mem_init(&arena,4096),0);
      toad_node_t *copy = toad_node_copy(root,&arena);
      toad_free(root);
      check_not_null(copy);
      check_equal(copy->data.block.count,(size_t)2);
      toad_node_t *generator = copy->data.block.statements[0];
      check_equal(generator->type,TOAD_NODE_GENERATOR_FUNCTION);
      toad_node_t *body = generator->data.func_def.body;
      check(body->data.block.is_generator);
      check(body->data.block.is_async_body);
      check_equal(body->annotation->name,"AsyncGenerator");
      check_equal(body->data.block.statements[0]->type,TOAD_NODE_YIELD);
      toad_node_t *loop = copy->data.block.statements[1];
      check_equal(loop->type,TOAD_NODE_FOR_IN);
      check_equal(loop->data.for_in.of_values,TOAD_FOR_AWAIT);
      check_equal(loop->data.for_in.var_name,"x");
      mem_destroy(&arena);
    }

    it("copies checked types and distinguishes postfix assertions from prefix not") {
      const char *source = "out=(data! as number) satisfies number;";
      toad_node_t *root = toad_parse(source, strlen(source));
      check_not_null(root);
      mem_pool_t arena;
      check_equal(mem_init(&arena,4096),0);
      toad_node_t *copy = toad_node_copy(root,&arena);
      toad_free(root);
      check_not_null(copy);
      check_equal(toad_node_count(copy),(size_t)6);
      check_equal(toad_node_depth(copy),(size_t)6);
      toad_node_t *check_node = copy->data.block.statements[0]->data.assignment.value;
      check_equal(check_node->type,TOAD_NODE_TYPE_ASSERTION);
      check_equal(check_node->data.type_assertion.kind,TOAD_ASSERT_SATISFIES);
      check_equal(check_node->annotation->name,"number");
      toad_node_t *cast = check_node->data.type_assertion.expression;
      check_equal(cast->data.type_assertion.kind,TOAD_ASSERT_AS);
      check_equal(cast->annotation->name,"number");
      check_equal(cast->data.type_assertion.expression->data.type_assertion.kind,TOAD_ASSERT_NON_NULL);
      mem_destroy(&arena);
    }

    it("copies type precedence, mapped binders, defaults and tuple tails into the destination arena") {
      const char *source =
          "type Row<T=number>=T&{id:number}|null extends object?T:never;"
          "type Patch<T>={readonly [K in keyof T as K extends 'tag'?never:K]?:T[K]};"
          "type Packet=[tag:string,...values:int64[]];"
          "type Value<T>=T extends {amount:infer V extends number}?V:never;";
      toad_node_t *root = toad_parse(source, strlen(source));
      check_not_null(root);
      mem_pool_t arena;
      check_equal(mem_init(&arena, 4096), 0);
      toad_node_t *copy = toad_node_copy(root, &arena);
      toad_free(root);
      check_not_null(copy);
      check_equal(copy->data.block.count, (size_t)4);
      toad_node_t *row = copy->data.block.statements[0];
      check_equal(row->type, TOAD_NODE_TYPE_ALIAS);
      check_equal(row->type_args->name, "T");
      check_equal(row->type_args->result->name, "number");
      check_equal(row->annotation->name, "@conditional");
      toad_type_t *subject = row->annotation->children;
      check_equal(subject->kind, TOAD_TYPE_UNION);
      check_equal(subject->children->name, "@intersection");
      check_equal(subject->children->children->next->children->key, "id");
      check_equal(subject->children->next->name, "null");
      check_equal(subject->next->name, "object");
      check_equal(subject->next->next->name, "T");
      check_equal(subject->next->next->next->name, "never");
      toad_type_t *patch = copy->data.block.statements[1]->annotation;
      check_equal(patch->name, "@mapped");
      check_equal(patch->children->name, "K");
      check_equal(patch->children->optional, 1);
      check((patch->children->qualifiers & TOAD_READONLY_FIELD) != 0);
      check_equal(patch->children->children->name, "@keyof");
      toad_type_t *keys = patch->children->children->next;
      check_not_null(keys);
      check_equal(keys->name, "@conditional");
      check_equal(keys->children->name, "K");
      check_equal(keys->children->next->literal.text.data, "tag");
      check_equal(patch->children->result->name, "@index");
      check_equal(patch->children->result->result->name, "K");
      toad_type_t *tuple = copy->data.block.statements[2]->annotation;
      check_equal(tuple->kind, TOAD_TYPE_TUPLE);
      check_equal(tuple->children->key, "tag");
      check_equal(tuple->result->kind, TOAD_TYPE_ARRAY);
      check_equal(tuple->result->key, "values");
      check_equal(tuple->result->children->name, "int64");
      toad_type_t *choice = copy->data.block.statements[3]->annotation;
      toad_type_t *pattern = choice->children->next->children;
      check_equal(pattern->key, "amount");
      check_equal(pattern->name, "@infer");
      check_equal(pattern->children->name, "V");
      check_equal(pattern->result->name, "number");
      check_equal(choice->children->next->next->name, "V");
      mem_destroy(&arena);
    }

    it("retains generic declarations on methods without bodies and callable types") {
      const char *source =
          "interface Api<T>{read<K extends keyof T>(row:T,key:K):T[K];}"
          "abstract class A{abstract id<U>(v:U):U;}"
          "type Fn=<V extends number=42>(x:V)=>V;";
      toad_node_t *root = toad_parse(source, strlen(source));
      check_not_null(root);
      mem_pool_t arena;
      check_equal(mem_init(&arena, 4096), 0);
      toad_node_t *copy = toad_node_copy(root, &arena);
      toad_free(root);
      check_not_null(copy);
      toad_node_t **items = copy->data.block.statements;
      toad_node_t *read = items[0]->data.class_def.methods[0];
      check(read->data.method.body == NULL);
      check_equal(read->type_args->name, "K");
      check_equal(read->type_args->children->name, "@keyof");
      check_equal(read->annotation->name, "@index");
      check_equal(items[1]->data.class_def.methods[0]->type_args->name, "U");
      toad_type_t *fn = items[2]->annotation;
      check_equal(fn->kind, TOAD_TYPE_CALLABLE);
      check_equal(fn->result->name, "V");
      check_equal(fn->result->next->name, "V");
      check_equal(fn->result->next->children->name, "number");
      check_equal(fn->result->next->result->literal.integer, (int64_t)42);
      mem_destroy(&arena);
    }

    it("copies raw spans and adjacent type substitutions after releasing the parse arena") {
      const char *source = "type Getter<K>=`get${Capitalize<K>}${1|2}!`;";
      toad_node_t *root = toad_parse(source, strlen(source));
      check_not_null(root);
      mem_pool_t arena;
      check_equal(mem_init(&arena, 4096), 0);
      toad_node_t *copy = toad_node_copy(root, &arena);
      toad_free(root);
      check_not_null(copy);
      toad_type_t *type = copy->data.block.statements[0]->annotation;
      check_equal(type->name, "@template");
      toad_type_t *part = type->children;
      check_equal(part->literal.text.data, "get");
      check_equal(part->next->name, "Capitalize");
      check_equal(part->next->children->name, "K");
      part = part->next->next;
      check_equal(part->literal.text.len, (size_t)0);
      check_equal(part->next->kind, TOAD_TYPE_UNION);
      check_equal(part->next->next->literal.text.data, "!");
      check(part->next->next->next == NULL);
      mem_destroy(&arena);
    }

    it("records and copies template interpolation trees in the destination arena") {
      const char *source = "x = `head\n  ${amount + 2} tail`;";
      toad_node_t *root = toad_parse(source, strlen(source));
      check_not_null(root);
      mem_pool_t arena;
      check((mem_init(&arena, 4096)) == (0));
      size_t count = toad_node_count(root);
      size_t depth = toad_node_depth(root);
      toad_node_t *copy = toad_node_copy(root, &arena);
      toad_free(root);
      check_not_null(copy);
      check((toad_node_count(copy)) == (count));
      check((toad_node_depth(copy)) == (depth));
      toad_node_t *value = copy->data.block.statements[0]->data.assignment.value;
      check((value->type) == (TOAD_NODE_TEMPLATE_STRING));
      check((value->data.template_string.part_count) == ((size_t)3));
      toad_node_t *expr = value->data.template_string.parts[1]->data.block.statements[0];
      check((expr->type) == (TOAD_NODE_BINARY_OP));
      check((expr->line) == (2));
      check((expr->data.binary.left->column) == (5));
      mem_destroy(&arena);
    }

    it("reports missing interpolation operands at their original line and column") {
      mem_pool_t arena;
      char message[256];
      int error = 0;
      check((mem_init(&arena, 4096)) == (0));
      check_null(parse_with_err("x = `head\n  ${1 + }`;", &arena, &error,
                                message, sizeof(message)));
      check((error) == (1));
      check_not_null(strstr(message, "line 2, col 9"));
      check_not_null(strstr(message, "expected an expression"));
      mem_destroy(&arena);
    }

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

    it("parses nullish coalescing between logical OR and the conditional operator") {
      const char *source =
          "a = left ?? right || fallback;"
          "b = left || right ?? fallback;"
          "c = left ?? right ? yes : no;"
          "d = first ?? second ?? fallback;";
      toad_node_t *root = toad_parse(source, strlen(source));
      toad_node_t *a;
      toad_node_t *b;
      toad_node_t *c;
      toad_node_t *d;

      check_not_null(root);
      check((root->data.block.count) == ((size_t)4u));

      a = root->data.block.statements[0]->data.assignment.value;
      check((a->type) == (TOAD_NODE_BINARY_OP));
      check((a->data.binary.op) == (toad_TOKEN_NULLISH));
      check((a->data.binary.right->type) == (TOAD_NODE_BINARY_OP));
      check((a->data.binary.right->data.binary.op) == (toad_TOKEN_OR));

      b = root->data.block.statements[1]->data.assignment.value;
      check((b->type) == (TOAD_NODE_BINARY_OP));
      check((b->data.binary.op) == (toad_TOKEN_NULLISH));
      check((b->data.binary.left->type) == (TOAD_NODE_BINARY_OP));
      check((b->data.binary.left->data.binary.op) == (toad_TOKEN_OR));

      c = root->data.block.statements[2]->data.assignment.value;
      check((c->type) == (TOAD_NODE_IF));
      check((c->data.if_stmt.condition->type) == (TOAD_NODE_BINARY_OP));
      check((c->data.if_stmt.condition->data.binary.op) == (toad_TOKEN_NULLISH));

      d = root->data.block.statements[3]->data.assignment.value;
      check((d->type) == (TOAD_NODE_BINARY_OP));
      check((d->data.binary.op) == (toad_TOKEN_NULLISH));
      check((d->data.binary.left->type) == (TOAD_NODE_BINARY_OP));
      check((d->data.binary.left->data.binary.op) == (toad_TOKEN_NULLISH));
      toad_free(root);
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
          "s = map{a: 1};"
          "function f(obj) { obj.x += 1; for (;;) { break; } for (var item in [1, 2]) { return; } }";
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
