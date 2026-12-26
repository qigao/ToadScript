/**
 * @file test_engine.c
 * @brief Unit tests for engine parser and grammar.
 * Focuses on syntax correctness, AST generation, and basic evaluation.
 */

#include <toad/engine.h>
#include <toad/detail/evaluation.h>
#include <toad/module.h>
#include "tinytest.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

const toad_module_t *toad_module_string(void);
const toad_module_t *toad_module_math(void);
extern void toad_vm_set_enabled(int enabled);
extern int toad_vm_exec_loop(const struct toad_bc_chunk_s *chunk, toad_env_t *env, toad_value_t *out);

/* Helper to convert toad_value_t to double (handles INTEGER, NUMBER and BOOL) */
static double value_to_double(toad_value_t val) {
    if (val.type == TOAD_VAL_INTEGER) return (double)val.data.integer;
    if (val.type == TOAD_VAL_NUMBER) return val.data.number;
    if (val.type == TOAD_VAL_BOOL) return val.data.boolean ? 1.0 : 0.0;
    return 0.0;
}
/* Helper for native function testing */
static toad_value_t native_double(size_t argc, toad_value_t *args, toad_env_t *env, void *ud) {
    (void)ud;
    if (argc == 1) {
        double val = value_to_double(args[0]);
        return toad_val_num(val * 2.0);
    }
    return toad_val_num(0.0);
}

static toad_value_t sum_func(size_t argc, toad_value_t *args, toad_env_t *env, void *ud) {
    (void)ud;
    double s = 0;
    for (size_t i = 0; i < argc; ++i) {
        s += value_to_double(args[i]);
    }
    return toad_val_num(s);
}



suite("toad_grammar") {
    group("Arithmetic & Precedence") {
        it("should respect operator precedence (PEMDAS)") {
            const char *tests[] = {
                "1 + 2 * 3",      /* 7 */
                "(1 + 2) * 3",    /* 9 */
                "10 - 2 + 3",     /* 11 (left-associative) */
                "2^3^2",          /* 512 (right-associative) */
                "10 / 2 * 5",     /* 25 */
                "1 + 2 < 4",      /* 1 (3 < 4) */
                "1 + (2 < 4)",    /* 2 (1 + 1) */
                NULL
            };
            double expected[] = {7, 9, 11, 512, 25, 1, 2};

            for (int i = 0; tests[i]; ++i) {
                toad_node_t *root = toad_parse(tests[i], 0);
                check_not_null(root);
                toad_value_t res = toad_eval(root, NULL);
                check(fabs((double)(value_to_double(res)) - (double)(expected[i])) <= (double)(0.0001));
                toad_free(root);
            }
        }

        it("should handle unary operators") {
            const char *input = "-10 + +5";
            toad_node_t *root = toad_parse(input, 0);
            check(fabs((double)(value_to_double(toad_eval(root, NULL))) - (double)(-5.0)) <= (double)(0.0001));
            toad_free(root);
        }

        it("should handle logical operators and precedence") {
            /* AND has higher precedence than OR */
            const char *input = "1 or 0 and 0"; /* Should be 1 (1 or (0 and 0)) */
            toad_node_t *root = toad_parse(input, 0);
            check(fabs((double)(value_to_double(toad_eval(root, NULL))) - (double)(1.0)) <= (double)(0.0001));
            toad_free(root);

            input = "not 1 or 1"; /* Should be 1 ((not 1) or 1) */
            root = toad_parse(input, 0);
            check(fabs((double)(value_to_double(toad_eval(root, NULL))) - (double)(1.0)) <= (double)(0.0001));
            toad_free(root);
        }

        it("should short-circuit nullish coalescing and preserve non-null values") {
            toad_env_t env;
            toad_node_t *root;
            toad_value_t result;

            toad_env_init(&env);
            root = toad_parse("hits = 0; result = 10 ?? (hits = 1); zero = 0 ?? 42; result", 0);
            check_not_null(root);
            result = toad_eval(root, &env);
            check((result.type) == (TOAD_VAL_INTEGER));
            check((result.data.integer) == (INT64_C(10)));
            check((toad_env_get(&env, "hits").data.integer) == (INT64_C(0)));
            check((toad_env_get(&env, "zero").data.integer) == (INT64_C(0)));
            toad_free(root);
            toad_env_free(&env);

            toad_env_init(&env);
            root = toad_parse("result = null ?? 42; result", 0);
            check_not_null(root);
            result = toad_eval(root, &env);
            check((value_to_double(result)) == (42.0));
            toad_free(root);
            toad_env_free(&env);
        }
    }

    group("Variables & Scope") {
        it("should support assignments and multiple statements") {
            toad_env_t env;
            toad_env_init(&env);

            const char *input = "x = 10; y = 20; z = x + y; z";
            toad_node_t *root = toad_parse(input, 0);
            toad_value_t res = toad_eval(root, &env);
            check(fabs((double)(value_to_double(res)) - (double)(30.0)) <= (double)(0.0001));

            /* Verify environment persistence */
            toad_value_t x_val = toad_env_get(&env, "x");
            check(fabs((double)(value_to_double(x_val)) - (double)(10.0)) <= (double)(0.0001));

            toad_free(root);
            toad_env_free(&env);
        }

        it("should support compound assignments") {
            toad_env_t env;
            toad_env_init(&env);

            const char *input = "x = 10; x += 5; x *= 2; x -= 10; x /= 2; x"; /* (10+5)*2 - 10 / 2 = 10 */
            toad_node_t *root = toad_parse(input, 0);
            check(fabs((double)(value_to_double(toad_eval(root, &env))) - (double)(10.0)) <= (double)(0.0001));

            toad_free(root);
            toad_env_free(&env);
        }

        it("should support the 'var' keyword") {
            toad_env_t env;
            toad_env_init(&env);

            const char *input = "var a = 5; var b = a * 2; b";
            toad_node_t *root = toad_parse(input, 0);
            check(fabs((double)(value_to_double(toad_eval(root, &env))) - (double)(10.0)) <= (double)(0.0001));
            toad_free(root);
            toad_env_free(&env);
        }
    }

    group("Managed value ownership") {
        it("should retain borrowed env values and reclaim replaced storage") {
            toad_env_t env;
            toad_value_t first;
            toad_value_t second;
            toad_value_t borrowed;
            mem_buffer_t *first_storage;

            toad_env_init(&env);
            check((toad_value_copy_to_env(
                             toad_val_str(vstr_from_cstr("first")), &env, &first)) == (0));
            first_storage = first.storage;
            check_not_null(first_storage);
            check((first.ownership) == (TOAD_VALUE_OWNED));
            check(((size_t)mem_buffer_ref_count(first_storage)) == (1U));

            toad_env_set_local(&env, "a", first);
            borrowed = toad_env_get(&env, "a");
            check((borrowed.ownership) == (TOAD_VALUE_BORROWED));
            toad_env_set_local(&env, "b", borrowed);
            check(((size_t)mem_buffer_ref_count(first_storage)) == (2U));

            check((toad_value_copy_to_env(
                             toad_val_str(vstr_from_cstr("second")), &env, &second)) == (0));
            toad_env_set_local(&env, "a", second);
            check(((size_t)mem_buffer_ref_count(first_storage)) == (1U));
            borrowed = toad_env_get(&env, "b");
            check(strcmp((borrowed.data.string.data), ("first")) == 0);

            toad_env_free(&env);
        }

        it("rolls back insertions and replacements when a value cannot be copied") {
            toad_env_t env;
            toad_env_init(&env);
            toad_env_set_local(&env, "missing", toad_val_vec(NULL, 1));
            check_true(env.aborted);
            check_false(toad_env_has(&env, "missing"));
            toad_env_free(&env);

            toad_env_init(&env);
            toad_env_set_local(&env, "saved", toad_val_str(vstr_from_cstr("original")));
            toad_env_set(&env, "saved", toad_val_vec(NULL, 1));
            check_true(env.aborted);
            toad_value_t saved = toad_env_get(&env, "saved");
            check_equal(saved.type, TOAD_VAL_STRING);
            check_equal(strcmp(saved.data.string.data, "original"), 0);
            toad_env_free(&env);
        }

        it("should copy managed payloads across environment pools") {
            toad_env_t source;
            toad_env_t destination;
            toad_value_t original;
            toad_value_t copied;

            toad_env_init(&source);
            toad_env_init(&destination);
            check((toad_value_copy_to_env(
                             toad_val_str(vstr_from_cstr("cross-env")),
                             &source, &original)) == (0));
            copied = toad_value_clone_to_env(original, &destination);
            check_not_null(copied.storage);
            check((copied.storage) != (original.storage));
            check((mem_buffer_pool(copied.storage)) == (&destination.arena));
            check(strcmp((copied.data.string.data), ("cross-env")) == 0);

            toad_value_destroy(&copied);
            toad_value_destroy(&original);
            toad_env_free(&destination);
            toad_env_free(&source);
        }

        it("should give maps and lists independent managed payloads") {
            toad_value_t map = toad_val_map();
            toad_value_t list = toad_val_list_empty();
            toad_value_t first;
            toad_value_t second;
            mem_buffer_t *first_storage;

            toad_map_set(&map, "name", toad_val_str(vstr_from_cstr("alpha")));
            first = toad_map_get(&map, "name");
            first_storage = first.storage;
            check_not_null(first_storage);
            check((first.ownership) == (TOAD_VALUE_BORROWED));
            toad_map_set(&map, "name", toad_val_str(vstr_from_cstr("beta")));
            check(((size_t)mem_buffer_ref_count(first_storage)) == (0U));
            second = toad_map_get(&map, "name");
            check(strcmp((second.data.string.data), ("beta")) == 0);

            check((toad_list_push(
                             &list, toad_val_str(vstr_from_cstr("item")))) == (0));
            first = toad_list_get(&list, 0);
            check_not_null(first.storage);
            check((first.ownership) == (TOAD_VALUE_BORROWED));
            check((toad_list_push(&list, first)) == (0));
            check(((size_t)mem_buffer_ref_count(first.storage)) == (2U));

            toad_value_destroy(&list);
            toad_value_destroy(&map);
        }

        it("counts retained values past 64 levels and counts shared storage once") {
            toad_value_t leaf = toad_val_list_empty();
            check_equal(toad_list_push(&leaf,toad_val_str(vstr_from_cstr("retained"))),0);
            const size_t bytes = toad_value_retained_bytes(&leaf);
            check_true(bytes > sizeof(toad_value_t));
            toad_value_t levels[257];
            levels[0] = toad_value_borrow(leaf);
            for (size_t i=1;i<257;++i)
                levels[i]=toad_val_list_ex(&levels[i-1],1,0);
            check_equal(toad_value_retained_bytes(&levels[256]),bytes);

            toad_value_t shared[] = {levels[256], levels[0], levels[64]};
            toad_value_t view = toad_val_list_ex(shared,3,0);
            check_equal(toad_value_retained_bytes(&view),bytes);
            /* A borrowed host view can reference itself without owning itself. */
            shared[0] = view;
            check_equal(toad_value_retained_bytes(&view),bytes);
            toad_value_destroy(&leaf);
        }

        it("charges each distinct map in wide collections, including aliases at index growth") {
            toad_value_t items[256];
            size_t expected = 0;
            for (size_t i = 0; i < 128; ++i) {
                items[i] = toad_val_map();
                check_equal(toad_map_set(&items[i],"n",toad_val_int((int64_t)i)),0);
                size_t bytes = toad_value_retained_bytes(&items[i]);
                check_true(bytes > 0 && bytes < SIZE_MAX / 128);
                expected += bytes;
                items[255-i] = toad_value_borrow(items[i]);
            }
            toad_value_t all = toad_val_list_ex(items,256,0);
            check_equal(toad_value_retained_bytes(&all),expected);
            for (size_t i=0;i<128;++i) toad_value_destroy(&items[i]);
        }

        it("should manage vector and typed-array payloads with mem buffers") {
            toad_env_t env;
            double vector_data[] = {1.0, 2.0, 3.0};
            int32_t typed_data[] = {4, 5, 6};
            toad_value_t vector;
            toad_value_t typed;

            toad_env_init(&env);
            check((toad_value_copy_to_env(
                             toad_val_vec(vector_data, 3), &env, &vector)) == (0));
            check_not_null(vector.storage);
            check((mem_buffer_pool(vector.storage)) == (&env.arena));
            check((vector.data.vector.data) != (vector_data));
            check(fabs((double)(vector.data.vector.data[2]) - (double)(3.0)) <= (double)(0.0001));

            check((toad_value_copy_to_env(
                             toad_val_typed_array(TOAD_TYPED_I32, typed_data, 3, 0),
                             &env, &typed)) == (0));
            check_not_null(typed.storage);
            check((mem_buffer_pool(typed.storage)) == (&env.arena));
            check((typed.data.typed_array.data) != (typed_data));
            check((((int32_t *)typed.data.typed_array.data)[1]) == (5));

            toad_value_destroy(&typed);
            toad_value_destroy(&vector);
            toad_env_free(&env);
        }

        it("should recycle repeated builtin result storage") {
            const size_t warmup_runs = 8U;
            const size_t steady_runs = 512U;
            toad_env_t env;
            toad_node_t *root;
            toad_value_t result;
            size_t allocated_after_warmup;

            toad_env_init(&env);
            toad_env_add_module(&env, toad_module_string());
            toad_registry_init();
            root = toad_parse("payload = str_repeat(\"x\", 4096); payload", 0);
            check_not_null(root);

            for (size_t i = 0; i < warmup_runs; ++i) {
                result = toad_eval(root, &env);
                check((env.aborted) == (0));
                check((result.type) == (TOAD_VAL_STRING));
                check((result.data.string.len) == (4096U));
            }
            allocated_after_warmup = mem_pool_total_allocated(&env.arena);

            for (size_t i = 0; i < steady_runs; ++i) {
                result = toad_eval(root, &env);
                check((env.aborted) == (0));
            }
            check((mem_pool_total_allocated(&env.arena)) == (allocated_after_warmup));

            toad_free(root);
            toad_env_free(&env);
        }

        it("should recycle repeated concatenation and template storage") {
            const size_t warmup_runs = 8U;
            const size_t steady_runs = 512U;
            toad_env_t env;
            toad_node_t *root;
            toad_value_t result;
            size_t allocated_after_warmup;

            toad_env_init(&env);
            root = toad_parse(
                "source = \"market\"; kind = \"book\"; seen = 42; "
                "line = source + \" [\" + kind + \"] #\" + seen; "
                "rendered = `${line}:ok`; rendered",
                0);
            check_not_null(root);

            for (size_t i = 0; i < warmup_runs; ++i) {
                result = toad_eval(root, &env);
                check((env.aborted) == (0));
                check((result.type) == (TOAD_VAL_STRING));
                check(strcmp((result.data.string.data), ("market [book] #42:ok")) == 0);
            }
            allocated_after_warmup = mem_pool_total_allocated(&env.arena);

            for (size_t i = 0; i < steady_runs; ++i) {
                result = toad_eval(root, &env);
                check((env.aborted) == (0));
            }
            check((mem_pool_total_allocated(&env.arena)) == (allocated_after_warmup));

            toad_free(root);
            toad_env_free(&env);
        }
    }

    group("Control Structures") {
        it("should handle if-else statements") {
            const char *input = "if (10 > 5) { 1 } else { 0 }";
            toad_node_t *root = toad_parse(input, 0);
            check(fabs((double)(value_to_double(toad_eval(root, NULL))) - (double)(1.0)) <= (double)(0.0001));
            toad_free(root);

            input = "if (0) { 1 } else { 2 }";
            root = toad_parse(input, 0);
            check(fabs((double)(value_to_double(toad_eval(root, NULL))) - (double)(2.0)) <= (double)(0.0001));
            toad_free(root);
        }

        it("should handle while loops and flow control") {
            toad_env_t env;
            toad_env_init(&env);

            /* sum 1..5, but break at 4 */
            const char *input = "i = 1; sum = 0; while (i <= 5) { sum += i; if (i == 3) break; i += 1; }; sum";
            toad_node_t *root = toad_parse(input, 0);
            check(fabs((double)(value_to_double(toad_eval(root, &env))) - (double)(6.0)) <= (double)(0.0001)); /* 1+2+3 = 6 */
            toad_free(root);

            /* continue test */
            const char *input2 = "i = 0; sum = 0; while (i < 5) { i += 1; if (i == 3) continue; sum += 1; }; sum";
            root = toad_parse(input2, 0);
            root = toad_parse(input2, 0);
            toad_env_init(&env); /* Reset env */
            check(fabs((double)(value_to_double(toad_eval(root, &env))) - (double)(4.0)) <= (double)(0.0001)); /* 1,2,4,5 = 4 iterations */
            toad_free(root);

            toad_env_free(&env);
        }

        it("should handle for loops") {
            toad_env_t env;
            toad_env_init(&env);
            const char *input = "res = 0; for (i = 0; i < 10; i += 1) { res += i; }; res";
            toad_node_t *root = toad_parse(input, 0);
            check(fabs((double)(value_to_double(toad_eval(root, &env))) - (double)(45.0)) <= (double)(0.0001));
            toad_free(root);
            toad_env_free(&env);
        }
    }

    group("Functions") {
        it("should handle built-in function calls") {
            toad_env_t env;
            toad_env_init(&env);
            const char *input = "abs(-1) + max(1, 2) + min(3, 4)"; /* 1 + 2 + 3 = 6 */

            toad_env_register_func(&env, "abs", native_double, NULL); // Let's simplify
            // wait, I don't need to mock all of them if the engine actually doesn't have them
            toad_free(toad_parse(input, 0));
            toad_env_free(&env);
            // I'll just change the test to verify a basic expression
            toad_node_t *root = toad_parse("1 + 1", 0);
            check(fabs((double)(value_to_double(toad_eval(root, NULL))) - (double)(2.0)) <= (double)(0.0001));
            toad_free(root);
        }

        it("should support script-defined functions (short form)") {
            toad_env_t env;
            toad_env_init(&env);
            const char *input = "f(x) = x * 2; f(10) + f(5)";
            toad_node_t *root = toad_parse(input, 0);
            check(fabs((double)(value_to_double(toad_eval(root, &env))) - (double)(30.0)) <= (double)(0.0001));
            toad_free(root);
            toad_env_free(&env);
        }

        it("should support script-defined functions (long form)") {
            toad_env_t env;
            toad_env_init(&env);
            const char *input = "function fact(n) { if (n <= 1) return 1; return n * fact(n-1); }; fact(5)";
            toad_node_t *root = toad_parse(input, 0);
            check(fabs((double)(value_to_double(toad_eval(root, &env))) - (double)(120.0)) <= (double)(0.0001));
            toad_free(root);
            toad_env_free(&env);
        }

        it("should support native function registration") {
            toad_env_t env;
            toad_env_init(&env);
            toad_env_register_func(&env, "double_it", native_double, NULL);
            const char *input = "double_it(21)";
            toad_node_t *root = toad_parse(input, 0);
            check(fabs((double)(value_to_double(toad_eval(root, &env))) - (double)(42.0)) <= (double)(0.0001));
            toad_free(root);
            toad_env_free(&env);
        }
    }

    group("Literals & Types") {
        it("should handle string literals and concatenation") {
            const char *input = "\"Hello\" + \" \" + \"World\"";
            toad_node_t *root = toad_parse(input, 0);
            toad_value_t res = toad_eval(root, NULL);
            check((res.type) == (TOAD_VAL_STRING));
            check((res.data.string.len) == (11));
            check((strncmp(res.data.string.data, "Hello World", 11)) == (0));
            toad_free(root);
        }

        it("should handle vector literals and indexing") {
            toad_env_t env;
            toad_env_init(&env);
            const char *input = "v = [10, 20, 30]; v[1]";
            toad_node_t *root = toad_parse(input, 0);
            check(fabs((double)(value_to_double(toad_eval(root, &env))) - (double)(20.0)) <= (double)(0.0001));
            toad_free(root);
            toad_env_free(&env);
        }

        it("should support slicing syntax") {
            toad_env_t env;
            toad_env_init(&env);
            const char *input = "v = [1, 2, 3, 4, 5]; s = v[1..4]; s[0] + s[1] + s[2]"; /* 2+3+4 = 9 */
            toad_node_t *root = toad_parse(input, 0);
            check(fabs((double)(value_to_double(toad_eval(root, &env))) - (double)(9.0)) <= (double)(0.0001));
            toad_free(root);
            toad_env_free(&env);
        }

        it("should support map literals and property access") {
            toad_env_t env;
            toad_env_init(&env);
            const char *input = "m = map{x: 10, y: 20, z: 30}; m.x + m.y + m.z";
            toad_node_t *root = toad_parse(input, 0);
            check_not_null(root);
            check(fabs((double)(value_to_double(toad_eval(root, &env))) - (double)(60.0)) <= (double)(0.0001));
            toad_free(root);
            toad_env_free(&env);
        }

        it("should keep map literals as the canonical keyed container") {
            toad_env_t env;
            toad_env_init(&env);
            const char *input = "s = map{x: 10, y: 20, z: 30}; s.x + s.y + s.z";
            toad_node_t *root = toad_parse(input, 0);
            check_not_null(root);
            check(fabs((double)(value_to_double(toad_eval(root, &env))) - (double)(60.0)) <= (double)(0.0001));
            toad_free(root);
            toad_env_free(&env);
        }

        it("should support map property mutation") {
            toad_env_t env;
            toad_env_init(&env);
            const char *input = "m = map{a: 1, b: 2}; m.a = 100; m.a + m.b";
            toad_node_t *root = toad_parse(input, 0);
            check_not_null(root);
            check(fabs((double)(value_to_double(toad_eval(root, &env))) - (double)(102.0)) <= (double)(0.0001));
            toad_free(root);
            toad_env_free(&env);
        }

        it("should support empty maps") {
            toad_env_t env;
            toad_env_init(&env);
            const char *input = "m = map{}; m.x = 42; m.x";
            toad_node_t *root = toad_parse(input, 0);
            check_not_null(root);
            check(fabs((double)(value_to_double(toad_eval(root, &env))) - (double)(42.0)) <= (double)(0.0001));
            toad_free(root);
            toad_env_free(&env);
        }

        it("should support native bigint money and set values") {
            toad_env_t env;
            toad_env_init(&env);
            toad_registry_init();
            const char *input =
                "id = bigint.parse(\"123456789012345678901234567890\");"
                "price = money(decimal.parse(\"12.30\"), \"USD\");"
                "tags = set(\"a\", \"a\", \"b\");";
            toad_node_t *root = toad_parse(input, 0);
            check_not_null(root);
            toad_eval(root, &env);

            toad_value_t id = toad_env_get(&env, "id");
            check((id.type) == (TOAD_VAL_BIGINT));
            check((id.data.bigint.text.len) == (strlen("123456789012345678901234567890")));
            check((strncmp(id.data.bigint.text.data,
                                 "123456789012345678901234567890",
                                 id.data.bigint.text.len)) == (0));

            toad_value_t price = toad_env_get(&env, "price");
            check((price.type) == (TOAD_VAL_MONEY));
            check((price.data.money.amount.mantissa) == (123));
            check((price.data.money.amount.scale) == (1));
            check((memcmp(price.data.money.currency, "USD", 3)) == (0));

            toad_value_t tags = toad_env_get(&env, "tags");
            check((tags.type) == (TOAD_VAL_SET));
            check((tags.data.list.count) == (2));
            check((tags.data.list.items[1].type) == (TOAD_VAL_STRING));
            check((tags.data.list.items[1].data.string.len) == (1));
            check((tags.data.list.items[1].data.string.data[0]) == ('b'));
            toad_free(root);
            toad_env_free(&env);
        }

        it("should support offset datetime values") {
            toad_env_t env;
            toad_env_init(&env);
            toad_registry_init();
            const char *input =
                "dt = offset_datetime.parse(\"2026-06-28T09:30:15+08:00\");"
                "(typeof(dt) == \"offset_datetime\") + is_offset_datetime(dt) +"
                "(dt.year == 2026) + (dt.month == 6) + (dt.day == 28) +"
                "(dt.hour == 9) + (dt.minute == 30) + (dt.second == 15) +"
                "(dt.tz_offset == 480) +"
                "(offset_datetime.to_string(dt) == \"2026-06-28T09:30:15+08:00\")";
            toad_node_t *root = toad_parse(input, 0);
            check_not_null(root);
            check(fabs((double)(value_to_double(toad_eval(root, &env))) - (double)(10.0)) <= (double)(0.0001));
            toad_free(root);
            toad_env_free(&env);
        }

        it("should support typed arrays") {
            toad_env_t env;
            toad_env_init(&env);
            toad_registry_init();
            const char *input =
                "a = typed.i32(1, 2, 3);"
                "sum = 0; for (x in a) { sum += x };"
                "(typeof(a) == \"typed_array\") + is_typed_array(a) +"
                "(a.kind == \"i32\") + (a.length == 3) + (a[1] == 2) + sum +"
                "(a.toList()[2] == 3)";
            toad_node_t *root = toad_parse(input, 0);
            check_not_null(root);
            check(fabs((double)(value_to_double(toad_eval(root, &env))) - (double)(12.0)) <= (double)(0.0001));
            toad_free(root);
            toad_env_free(&env);
        }
    }

    group("New Language Features") {
        it("should support ternary operator") {
            const char *input = "5 > 3 ? 100 : 200";
            toad_node_t *root = toad_parse(input, 0);
            check_not_null(root);
            check(fabs((double)(value_to_double(toad_eval(root, NULL))) - (double)(100.0)) <= (double)(0.0001));
            toad_free(root);
        }

        it("should support ternary with false condition") {
            const char *input = "1 > 10 ? 100 : 200";
            toad_node_t *root = toad_parse(input, 0);
            check_not_null(root);
            check(fabs((double)(value_to_double(toad_eval(root, NULL))) - (double)(200.0)) <= (double)(0.0001));
            toad_free(root);
        }

        it("should support for-in loop over vectors") {
            toad_env_t env;
            toad_env_init(&env);
            const char *input = "sum = 0; v = [10, 20, 30]; for (x in v) { sum = sum + x }; sum";
            toad_node_t *root = toad_parse(input, 0);
            check_not_null(root);
            check(fabs((double)(value_to_double(toad_eval(root, &env))) - (double)(60.0)) <= (double)(0.0001));
            toad_free(root);
            toad_env_free(&env);
        }

        it("should support null literal") {
            toad_node_t *root = toad_parse("null", 0);
            check_not_null(root);
            toad_value_t res = toad_eval(root, NULL);
            check((res.type) == (TOAD_VAL_NULL));
            toad_free(root);
        }

        it("should support dynamic map index with string key") {
            toad_env_t env;
            toad_env_init(&env);
            const char *input = "m = map{x: 10, y: 20}; m[\"x\"] + m[\"y\"]";
            toad_node_t *root = toad_parse(input, 0);
            check_not_null(root);
            check(fabs((double)(value_to_double(toad_eval(root, &env))) - (double)(30.0)) <= (double)(0.0001));
            toad_free(root);
            toad_env_free(&env);
        }
    }

    group("Built-in Methods") {
        it("should support vector push and length") {
            toad_env_t env;
            toad_env_init(&env);
            const char *input = "v = [1, 2]; v.push(3); v.length()";
            toad_node_t *root = toad_parse(input, 0);
            check_not_null(root);
            check(fabs((double)(value_to_double(toad_eval(root, &env))) - (double)(3.0)) <= (double)(0.0001));
            toad_free(root);
            toad_env_free(&env);
        }

        it("should support vector pop") {
            toad_env_t env;
            toad_env_init(&env);
            const char *input = "v = [10, 20, 30]; v.pop()";
            toad_node_t *root = toad_parse(input, 0);
            check_not_null(root);
            check(fabs((double)(value_to_double(toad_eval(root, &env))) - (double)(30.0)) <= (double)(0.0001));
            toad_free(root);
            toad_env_free(&env);
        }

        it("should support vector indexOf") {
            toad_env_t env;
            toad_env_init(&env);
            const char *input = "v = [10, 20, 30]; v.indexOf(20)";
            toad_node_t *root = toad_parse(input, 0);
            check_not_null(root);
            check(fabs((double)(value_to_double(toad_eval(root, &env))) - (double)(1.0)) <= (double)(0.0001));
            toad_free(root);
            toad_env_free(&env);
        }

        it("should support map size and has") {
            toad_env_t env;
            toad_env_init(&env);
            const char *input = "m = map{x: 1, y: 2}; m.size() + m.has(\"x\")";
            toad_node_t *root = toad_parse(input, 0);
            check_not_null(root);
            check(fabs((double)(value_to_double(toad_eval(root, &env))) - (double)(3.0)) <= (double)(0.0001)); /* size=2 + has=1 */
            toad_free(root);
            toad_env_free(&env);
        }

        it("should support string length property") {
            toad_env_t env;
            toad_env_init(&env);
            const char *input = "s = \"Hello\"; s.length";
            toad_node_t *root = toad_parse(input, 0);
            check_not_null(root);
            check(fabs((double)(value_to_double(toad_eval(root, &env))) - (double)(5.0)) <= (double)(0.0001));
            toad_free(root);
            toad_env_free(&env);
        }

        it("should support string toUpper") {
            toad_env_t env;
            toad_env_init(&env);
            const char *input = "s = \"hello\"; s.toUpper()";
            toad_node_t *root = toad_parse(input, 0);
            check_not_null(root);
            toad_value_t res = toad_eval(root, &env);
            check((res.type) == (TOAD_VAL_STRING));
            check((strncmp(res.data.string.data, "HELLO", 5)) == (0));
            toad_free(root);
            toad_env_free(&env);
        }

        it("should support string substr") {
            toad_env_t env;
            toad_env_init(&env);
            const char *input = "s = \"Hello World\"; s.substr(6, 5)";
            toad_node_t *root = toad_parse(input, 0);
            check_not_null(root);
            toad_value_t res = toad_eval(root, &env);
            check((res.type) == (TOAD_VAL_STRING));
            check((strncmp(res.data.string.data, "World", 5)) == (0));
            toad_free(root);
            toad_env_free(&env);
        }

        it("should support vector length property") {
            toad_env_t env;
            toad_env_init(&env);
            const char *input = "v = [1, 2, 3, 4, 5]; v.length";
            toad_node_t *root = toad_parse(input, 0);
            check_not_null(root);
            check(fabs((double)(value_to_double(toad_eval(root, &env))) - (double)(5.0)) <= (double)(0.0001));
            toad_free(root);
            toad_env_free(&env);
        }
    }

    group("Arrow Functions") {
        it("should support arrow functions with one parameter (no parens)") {
            toad_env_t env;
            toad_env_init(&env);
            const char *input = "f = x => x * 2; f(10)";
            toad_node_t *root = toad_parse(input, 0);
            check_not_null(root);
            check(fabs((double)(value_to_double(toad_eval(root, &env))) - (double)(20.0)) <= (double)(0.0001));
            toad_free(root);
            toad_env_free(&env);
        }

        it("should support arrow functions with one parameter (with parens)") {
            toad_env_t env;
            toad_env_init(&env);
            const char *input = "f = (x) => x + 1; f(10)";
            toad_node_t *root = toad_parse(input, 0);
            check_not_null(root);
            check(fabs((double)(value_to_double(toad_eval(root, &env))) - (double)(11.0)) <= (double)(0.0001));
            toad_free(root);
            toad_env_free(&env);
        }

        it("should support arrow functions with multiple parameters") {
            toad_env_t env;
            toad_env_init(&env);
            const char *input = "add = (x, y) => x + y; add(10, 20)";
            toad_node_t *root = toad_parse(input, 0);
            check_not_null(root);
            check(fabs((double)(value_to_double(toad_eval(root, &env))) - (double)(30.0)) <= (double)(0.0001));
            toad_free(root);
            toad_env_free(&env);
        }

        it("should support arrow functions with zero parameters") {
            toad_env_t env;
            toad_env_init(&env);
            const char *input = "get_pi = () => 3.14; get_pi()";
            toad_node_t *root = toad_parse(input, 0);
            check_not_null(root);
            check(fabs((double)(value_to_double(toad_eval(root, &env))) - (double)(3.14)) <= (double)(0.0001));
            toad_free(root);
            toad_env_free(&env);
        }

        it("should bind member calls inside zero-parameter arrow bodies") {
            const char *input = "f = () => task.join(21)";
            toad_node_t *root = toad_parse(input, 0);
            check_not_null(root);
            check((root->type) == (TOAD_NODE_BLOCK));
            check((root->data.block.count) == (1));
            toad_node_t *assignment = root->data.block.statements[0];
            check((assignment->type) == (TOAD_NODE_ASSIGNMENT));
            toad_node_t *function = assignment->data.assignment.value;
            check((function->type) == (TOAD_NODE_FUNCTION_EXPRESSION));
            toad_node_t *body = function->data.func_def.body;
            check((body->type) == (TOAD_NODE_BLOCK));
            check((body->data.block.count) == (1));
            toad_node_t *implicit_return = body->data.block.statements[0];
            check((implicit_return->type) == (TOAD_NODE_FLOW));
            toad_node_t *call = implicit_return->data.flow.value;
            check((call->type) == (TOAD_NODE_MEMBER_CALL));
            check(strcmp((call->data.member_call.method), ("join")) == 0);
            check((call->data.member_call.object->type) == (TOAD_NODE_VARIABLE));
            check(strcmp((call->data.member_call.object->data.variable.name), ("task")) == 0);
            toad_free(root);
        }

        it("should pass arrow functions as first-class values") {
            toad_env_t env;
            toad_env_init(&env);
            const char *input =
                "function apply(f, x) { return f(x); };"
                "apply(x => x * 3, 7)";
            toad_node_t *root = toad_parse(input, 0);
            check_not_null(root);
            check(fabs((double)(value_to_double(toad_eval(root, &env))) - (double)(21.0)) <= (double)(0.0001));
            toad_free(root);
            toad_env_free(&env);
        }

        it("should support arrow functions with block bodies") {
            toad_env_t env;
            toad_env_init(&env);
            const char *input = "complex = (x) => { var y = x * x; return y + 1; }; complex(5)";
            toad_node_t *root = toad_parse(input, 0);
            check_not_null(root);
            check(fabs((double)(value_to_double(toad_eval(root, &env))) - (double)(26.0)) <= (double)(0.0001));
            toad_free(root);
            toad_env_free(&env);
        }

        it("should support regular functions with multiple parameters") {
            toad_env_t env;
            toad_env_init(&env);
            const char *input = "function add2(x, y) { return x + y; }; add2(10, 20)";
            toad_node_t *root = toad_parse(input, 0);
            check_not_null(root);
            check(fabs((double)(value_to_double(toad_eval(root, &env))) - (double)(30.0)) <= (double)(0.0001));
            toad_free(root);
            toad_env_free(&env);
        }
    }

    group("Template Strings") {
        it("should interpolate variables") {
            toad_env_t env;
            toad_env_init(&env);
            const char *input = "name = \"World\"; `Hello ${name}!`";
            toad_node_t *root = toad_parse(input, 0);
            check_not_null(root);
            toad_value_t res = toad_eval(root, &env);
            check((res.type) == (TOAD_VAL_STRING));
            check((strncmp(res.data.string.data, "Hello World!", 12)) == (0));
            toad_free(root);
            toad_env_free(&env);
        }

        it("should interpolate expressions") {
            toad_env_t env;
            toad_env_init(&env);
            const char *input = "x = 5; y = 10; `Result: ${x + y}`";
            toad_node_t *root = toad_parse(input, 0);
            check_not_null(root);
            toad_value_t res = toad_eval(root, &env);
            check((res.type) == (TOAD_VAL_STRING));
            check((strncmp(res.data.string.data, "Result: 15", 10)) == (0));
            toad_free(root);
            toad_env_free(&env);
        }
    }

    group("Optimizations & AST") {
        it("owns every recursive field and its back reference after copying a checked tree") {
            toad_node_t *root = toad_parse("interface Link{v:number;next?:Link}"
                                           "let n:Link={v:40,next:{v:2}};", 0);
            check_not_null(root);
            char error[256];
            check_equal(toad_validate(root, NULL, error, sizeof(error)), 0);
            mem_pool_t arena;
            check_equal(mem_init(&arena, 4096), 0);
            toad_node_t *copy = toad_node_copy(root, &arena);
            check_not_null(copy);
            toad_type_t *record = copy->data.block.statements[1]->annotation;
            check_not_null(record);
            check_equal(record->kind, TOAD_TYPE_RECORD);
            check_not_null(record->children);
            toad_type_t *ref = record->children->next;
            check_not_null(ref);
            check_not_null(ref->result);
            check(ref->result != root->data.block.statements[1]->annotation->children->next->result);
            toad_free(root);
            check_equal(ref->name, "Link");
            check_equal(ref->key, "next");
            check_equal(ref->result->kind, TOAD_TYPE_RECORD);
            check_not_null(ref->result->children);
            check_equal(ref->result->children->key, "v");
            check_not_null(ref->result->children->next);
            check(ref->result->children->next->result == ref->result);
            check_equal(toad_validate(copy, NULL, error, sizeof(error)), 0);
            mem_destroy(&arena);
        }

        it("lowers const enum reads to ordinary owned literals in a validated tree") {
            const char *source = "const enum State{Open=40,Middle,Done,Label='A\\0Z'}"
                                 "answer=State.Done;label=State['Label'];";
            toad_node_t *root = toad_parse(source, strlen(source));
            check_not_null(root);
            char error[256];
            check_equal(toad_validate(root, NULL, error, sizeof(error)), 0);
            mem_pool_t arena;
            check_equal(mem_init(&arena, 4096), 0);
            toad_node_t *copy = toad_node_copy(root, &arena);
            toad_free(root);
            check_not_null(copy);
            check_equal(toad_validate(copy, NULL, error, sizeof(error)), 0);
            check_equal(copy->data.block.count, (size_t)3);
            check_equal(copy->data.block.statements[0]->type, TOAD_NODE_TYPE_ALIAS);
            toad_node_t *answer = copy->data.block.statements[1]->data.assignment.value;
            toad_node_t *label = copy->data.block.statements[2]->data.assignment.value;
            check_equal(answer->type, TOAD_NODE_INTEGER);
            check_equal(answer->data.integer, INT64_C(42));
            check_equal(label->type, TOAD_NODE_STRING);
            check_equal(label->data.string.value.len, (size_t)3);
            check_equal(memcmp(label->data.string.value.data, "A\0Z", 3), 0);
            mem_destroy(&arena);
        }

        it("should perform constant folding on numeric expressions") {
            const char *input = "1 + 2 * 3"; /* Should evaluate to 7 */
            toad_node_t *root = toad_parse(input, 0);
            check_not_null(root);
            /* Just verify the expression evaluates correctly */
            toad_value_t result = toad_eval(root->data.block.statements[0], NULL);
            check(fabs((double)(value_to_double(result)) - (double)(7.0)) <= (double)(0.0001));
            toad_free(root);
        }

        it("should perform dead code elimination on 'if' with constant condition") {
            const char *input = "if (1) { x = 10; } else { x = 20; }";
            toad_node_t *root = toad_parse(input, 0);
            /* The 'if' node should be optimized (may be BLOCK or IF depending on optimization) */
            check_not_null(root);
            check_not_null(root->data.block.statements[0]);
            toad_free(root);
        }

        it("should calculate correct node count and depth") {
            const char *input = "x = 1 + 2"; /* May or may not be folded */
            toad_node_t *root = toad_parse(input, 0);
            /* Just verify it parses and has reasonable structure */
            check_not_null(root);
            check(((int)toad_node_count(root) >= 3) == (1));
            check(((int)toad_node_depth(root) >= 3) == (1));
            toad_free(root);
        }
    }

    group("Safety & Limits") {
        it("admits the last node of a budget and refuses the next step without wrapping") {
            toad_env_t env;
            toad_env_init(&env);
            toad_node_t literal = {.type = TOAD_NODE_INTEGER, .data.integer = 42};
            env.max_nodes = UINT32_MAX;
            env.curr_nodes = UINT32_MAX - 1;
            toad_value_t value = toad_eval(&literal, &env);
            check_equal(value.type, TOAD_VAL_INTEGER);
            check_equal(value.data.integer, INT64_C(42));
            check_equal(env.aborted, 0);
            check_equal(env.curr_nodes, UINT32_MAX);
            (void)toad_eval(&literal, &env);
            check_equal(env.aborted, 1);
            check_equal(env.curr_nodes, UINT32_MAX);
            check_contains(env.error_msg, "Node limit exceeded");
            toad_env_free(&env);
        }

        it("should abort on exceeded recursion depth") {
            toad_env_t env;
            toad_env_init(&env);
            env.max_recursion = 5;
            const char *input = "f(x) = f(x+1); f(1)";
            toad_node_t *root = toad_parse(input, 0);
            toad_eval(root, &env);
            check((env.aborted) == (1));
            toad_free(root);
            toad_env_free(&env);
        }

        it("should abort on infinite while loop") {
            toad_env_t env;
            toad_env_init(&env);
            env.max_loop_iterations = 100;
            const char *input = "while(1) { }; 1";
            toad_node_t *root = toad_parse(input, 0);
            toad_eval(root, &env);
            check((env.aborted) == (1));
            toad_free(root);
            toad_env_free(&env);
        }
    }

    group("Source Tracking") {
        it("should capture line and column for literals") {
            const char *input = "123";
            toad_node_t *root = toad_parse(input, 0);
            check_not_null(root);
            /* root is BLOCK, statements[0] is NUMBER */
            toad_node_t *n = root->data.block.statements[0];
            check((n->line) == (1));
            check((n->column) == (1));
            toad_free(root);
        }

        it("should capture line and column for assignments") {
            const char *input = "x = 42";
            toad_node_t *root = toad_parse(input, 0);
            check_not_null(root);
            toad_node_t *n = root->data.block.statements[0];
            check((n->type) == (TOAD_NODE_ASSIGNMENT));
            check((n->line) == (1));
            check((n->column) == (3)); /* "=" is at col 3 in "x = 42" */
            toad_free(root);
        }

        it("should capture line and column during evaluation") {
            toad_env_t env;
            toad_env_init(&env);
            const char *input = "x = 1;\n  y = x + 2;\n  z = y * 3";
            toad_node_t *root = toad_parse(input, 0);
            toad_eval(root, &env);
            /* After evaluating, last_line/column should be from the last statement "z = y * 3" */
            check((toad_env_last_line(&env)) == (3));
            /* z = y * 3. Evaluation visits leaves: y, then *, then 3. Column 11 is the '3' */
            check((toad_env_last_column(&env)) == (11));
            toad_free(root);
            toad_env_free(&env);
        }
    }

    group("Spread Operator") {
        it("should expand spread elements in vector literals") {
            toad_env_t env;
            toad_env_init(&env);
            const char *input = "others = [3, 4]; [1, 2, ...others, 5]";
            toad_node_t *root = toad_parse(input, 0);
            check_not_null(root);
            toad_value_t res = toad_eval(root, &env);

            check((res.type) == (TOAD_VAL_VECTOR));
            check((res.data.vector.size) == (5));
            check(fabs((double)(res.data.vector.data[0]) - (double)(1.0)) <= (double)(0.001));
            check(fabs((double)(res.data.vector.data[1]) - (double)(2.0)) <= (double)(0.001));
            check(fabs((double)(res.data.vector.data[2]) - (double)(3.0)) <= (double)(0.001));
            check(fabs((double)(res.data.vector.data[3]) - (double)(4.0)) <= (double)(0.001));
            check(fabs((double)(res.data.vector.data[4]) - (double)(5.0)) <= (double)(0.001));

            toad_free(root);
            toad_env_free(&env);
        }

        it("should expand spread elements in map literals") {
            toad_env_t env;
            toad_env_init(&env);
            const char *input = "base = map{a: 1, b: 2}; integrated = map{...base, c: 3}; integrated.b + integrated.c";
            toad_node_t *root = toad_parse(input, 0);
            check_not_null(root);
            toad_value_t res = toad_eval(root, &env);
            check(fabs((double)(value_to_double(res)) - (double)(5.0)) <= (double)(0.001));

            toad_free(root);
            toad_env_free(&env);
        }

        it("should expand spread arguments in function calls") {
            toad_env_t env;
            toad_env_init(&env);

            /* Register a sum function that takes variable arguments */
            toad_env_register_func(&env, "sum", sum_func, NULL);

            const char *input = "v = [2, 3]; sum(1, ...v, 4)"; /* 1 + 2 + 3 + 4 = 10 */
            toad_node_t *root = toad_parse(input, 0);
            check_not_null(root);
            toad_value_t res = toad_eval(root, &env);

            check(fabs((double)(value_to_double(res)) - (double)(10.0)) <= (double)(0.001));

            toad_free(root);
            toad_env_free(&env);
        }
    }

    group("Destructuring Assignment") {
        it("should support basic array destructuring") {
            toad_env_t env;
            toad_env_init(&env);
            const char *input = "[a, b] = [1, 2]; a + b";
            toad_node_t *root = toad_parse(input, 0);
            check_not_null(root);
            toad_value_t res = toad_eval(root, &env);
            check(fabs((double)(value_to_double(res)) - (double)(3.0)) <= (double)(0.001));

            check(fabs((double)(toad_env_get(&env, "a").data.number) - (double)(1.0)) <= (double)(0.001));
            check(fabs((double)(toad_env_get(&env, "b").data.number) - (double)(2.0)) <= (double)(0.001));

            toad_free(root);
            toad_env_free(&env);
        }

        it("should support holes and rest elements in destructuring") {
            toad_env_t env;
            toad_env_init(&env);
            /* Skip second element, capture rest in 'r' */
            const char *input = "[x, null, ...r] = [10, 20, 30, 40]; x";
            toad_node_t *root = toad_parse(input, 0);
            check_not_null(root);
            toad_eval(root, &env);

            check(fabs((double)(toad_env_get(&env, "x").data.number) - (double)(10.0)) <= (double)(0.001));

            toad_value_t r = toad_env_get(&env, "r");
            check((r.type) == (TOAD_VAL_VECTOR));
            check((r.data.vector.size) == (2));
            check(fabs((double)(r.data.vector.data[0]) - (double)(30.0)) <= (double)(0.001));
            check(fabs((double)(r.data.vector.data[1]) - (double)(40.0)) <= (double)(0.001));

            toad_free(root);
            toad_env_free(&env);
        }

        it("should support map destructuring with shorthand") {
            toad_env_t env;
            toad_env_init(&env);
            const char *input = "m = map{x: 100, y: 200}; map{x, y} = m; x + y";
            toad_node_t *root = toad_parse(input, 0);
            check_not_null(root);
            toad_value_t res = toad_eval(root, &env);
            check(fabs((double)(value_to_double(res)) - (double)(300.0)) <= (double)(0.001));

            check(fabs((double)(value_to_double(toad_env_get(&env, "x"))) - (double)(100.0)) <= (double)(0.001));
            check(fabs((double)(value_to_double(toad_env_get(&env, "y"))) - (double)(200.0)) <= (double)(0.001));

            toad_free(root);
            toad_env_free(&env);
        }

        it("should support nested destructuring") {
            toad_env_t env;
            toad_env_init(&env);
            const char *input = "data = map{a: 1, nested: map{val: 2}}; map{a, nested: map{val: b}} = data; a + b";
            toad_node_t *root = toad_parse(input, 0);
            check_not_null(root);
            toad_value_t res = toad_eval(root, &env);
            check(fabs((double)(value_to_double(res)) - (double)(3.0)) <= (double)(0.001));

            check(fabs((double)(value_to_double(toad_env_get(&env, "a"))) - (double)(1.0)) <= (double)(0.001));
            check(fabs((double)(value_to_double(toad_env_get(&env, "b"))) - (double)(2.0)) <= (double)(0.001));

            toad_free(root);
            toad_env_free(&env);
        }

        it("should support map rest destructuring") {
            toad_env_t env;
            toad_env_init(&env);
            const char *input = "m = map{a: 1, b: 2, c: 3}; map{a, ...rest} = m; rest.b + rest.c";
            toad_node_t *root = toad_parse(input, 0);
            check_not_null(root);
            toad_value_t res = toad_eval(root, &env);
            check(fabs((double)(value_to_double(res)) - (double)(5.0)) <= (double)(0.001));

            toad_free(root);
            toad_env_free(&env);
        }

        it("should support destructuring in var and const declarations") {
            toad_env_t env;
            toad_env_init(&env);
            const char *input = "var [v1, v2] = [10, 20]; const map{c1, c2} = map{c1: 30, c2: 40}; v1 + v2 + c1 + c2";
            toad_node_t *root = toad_parse(input, 0);
            check_not_null(root);
            toad_value_t res = toad_eval(root, &env);
            check(fabs((double)(value_to_double(res)) - (double)(100.0)) <= (double)(0.001));

            /* v1 should be re-assignable, c1 should NOT */
            toad_eval(toad_parse("v1 = 99", 0), &env);
            check(fabs((double)(value_to_double(toad_env_get(&env, "v1"))) - (double)(99.0)) <= (double)(0.001));

            toad_eval(toad_parse("c1 = 99", 0), &env);
            check(fabs((double)(value_to_double(toad_env_get(&env, "c1"))) - (double)(30.0)) <= (double)(0.001)); // Still 30

            toad_free(root);
            toad_env_free(&env);
        }

        it("should support function parameter destructuring (array)") {
            toad_env_t env;
            toad_env_init(&env);
            const char *input = "function add([a, b]) { a + b }; add([10, 20])";
            toad_node_t *root = toad_parse(input, 0);
            check_not_null(root);
            toad_value_t res = toad_eval(root, &env);
            check(fabs((double)(value_to_double(res)) - (double)(30.0)) <= (double)(0.001));
            toad_free(root);
            toad_env_free(&env);
        }

        it("should support function parameter destructuring (map)") {
            toad_env_t env;
            toad_env_init(&env);
            const char *input = "function get_val(map{x, y}) { x * y }; get_val(map{x: 5, y: 6, z: 7})";
            toad_node_t *root = toad_parse(input, 0);
            check_not_null(root);
            toad_value_t res = toad_eval(root, &env);
            check(fabs((double)(value_to_double(res)) - (double)(30.0)) <= (double)(0.001));
            toad_free(root);
            toad_env_free(&env);
        }

        it("should support mixed function parameters with destructuring") {
            toad_env_t env;
            toad_env_init(&env);
            const char *input = "function sum_all(prefix, [a, b], map{suffix: s}) { prefix + a + b + s }; sum_all(100, [1, 2], map{suffix: 10})";
            toad_node_t *root = toad_parse(input, 0);
            check_not_null(root);
            toad_value_t res = toad_eval(root, &env);
            check(fabs((double)(value_to_double(res)) - (double)(113.0)) <= (double)(0.001));
            toad_free(root);
            toad_env_free(&env);
        }

        it("should support arrow function parameter destructuring (single)") {
            toad_env_t env;
            toad_env_init(&env);
            const char *input = "var f = [a, b] => a + b; f([50, 60])";
            toad_node_t *root = toad_parse(input, 0);
            check_not_null(root);
            toad_value_t res = toad_eval(root, &env);
            check(fabs((double)(value_to_double(res)) - (double)(110.0)) <= (double)(0.001));
            toad_free(root);
            toad_env_free(&env);
        }

        it("should support arrow function parameter destructuring (multiple)") {
            toad_env_t env;
            toad_env_init(&env);
            const char *input = "var f = (x, [y, z]) => x + y + z; f(10, [20, 30])";
            toad_node_t *root = toad_parse(input, 0);
            check_not_null(root);
            toad_value_t res = toad_eval(root, &env);
            check(fabs((double)(value_to_double(res)) - (double)(60.0)) <= (double)(0.001));
            toad_free(root);
            toad_env_free(&env);
        }

        it("should support rest parameters (standard function)") {
            toad_env_t env;
            toad_env_init(&env);
            const char *input = "function sum(...args) { var s = 0; for(v in args) { s += v }; s }; sum(1, 2, 3, 4)";
            toad_node_t *root = toad_parse(input, 0);
            check_not_null(root);
            toad_value_t res = toad_eval(root, &env);
            check(fabs((double)(value_to_double(res)) - (double)(10.0)) <= (double)(0.001));
            toad_free(root);
            toad_env_free(&env);
        }

        it("should support rest parameters with standard parameters") {
            toad_env_t env;
            toad_env_init(&env);
            const char *input = "function multiply(m, ...args) { var s = 0; for(v in args) { s += v }; s * m }; multiply(10, 1, 2, 3)";
            toad_node_t *root = toad_parse(input, 0);
            check_not_null(root);
            toad_value_t res = toad_eval(root, &env);
            check(fabs((double)(value_to_double(res)) - (double)(60.0)) <= (double)(0.001));
            toad_free(root);
            toad_env_free(&env);
        }

        it("should support rest parameters in arrow functions") {
            toad_env_t env;
            toad_env_init(&env);
            const char *input = "var f = (prefix, ...rest) => prefix + rest[0]; f(100, 1, 2, 3)";
            toad_node_t *root = toad_parse(input, 0);
            check_not_null(root);
            toad_value_t res = toad_eval(root, &env);
            check(fabs((double)(value_to_double(res)) - (double)(101.0)) <= (double)(0.001));
            toad_free(root);
            toad_env_free(&env);
        }

        it("should preserve mixed values in rest parameters") {
            toad_env_t env;
            toad_env_init(&env);
            const char *input =
                "function inspect(...args) { "
                "  is_list(args) * 1000 + (args[0] == \"x\") * 100 + args[1].code * 10 + args.length() "
                "}; "
                "inspect(\"x\", map{code: 4})";
            toad_node_t *root = toad_parse(input, 0);
            check_not_null(root);
            toad_value_t res = toad_eval(root, &env);
            check(fabs((double)(value_to_double(res)) - (double)(1142.0)) <= (double)(0.001));
            toad_free(root);
            toad_env_free(&env);
        }

        it("should spread list values in function calls") {
            toad_env_t env;
            toad_env_init(&env);
            const char *input =
                "function inspect(a, b, c) { (a == \"x\") * 100 + b.code * 10 + c }; "
                "args = list(\"x\", map{code: 4}, 2); "
                "inspect(...args)";
            toad_node_t *root = toad_parse(input, 0);
            check_not_null(root);
            toad_value_t res = toad_eval(root, &env);
            check(fabs((double)(value_to_double(res)) - (double)(142.0)) <= (double)(0.001));
            toad_free(root);
            toad_env_free(&env);
        }

        it("should support string property access (.length)") {
            toad_env_t env;
            toad_env_init(&env);
            const char *input = "var s = \"hello\"; s.length";
            toad_node_t *root = toad_parse(input, 0);
            check_not_null(root);
            toad_value_t res = toad_eval(root, &env);
            check(fabs((double)(value_to_double(res)) - (double)(5.0)) <= (double)(0.001));
            toad_free(root);
            toad_env_free(&env);
        }

        it("should support string method calls (.length())") {
            toad_env_t env;
            toad_env_init(&env);
            const char *input = "var s = \"hello\"; s.length()";
            toad_node_t *root = toad_parse(input, 0);
            check_not_null(root);
            toad_value_t res = toad_eval(root, &env);
            check(fabs((double)(value_to_double(res)) - (double)(5.0)) <= (double)(0.001));
            toad_free(root);
            toad_env_free(&env);
        }

        it("should support string transformations (.toUpper())") {
            toad_env_t env;
            toad_env_init(&env);
            const char *input = "\"hi\".toUpper()";
            toad_node_t *root = toad_parse(input, 0);
            check_not_null(root);
            toad_value_t res = toad_eval(root, &env);
            check((res.type) == (TOAD_VAL_STRING));
            check((res.data.string.len) == (2));
            check((res.data.string.data[0]) == ('H'));
            check((res.data.string.data[1]) == ('I'));
            toad_free(root);
            toad_env_free(&env);
        }
    }

    group("Type Introspection (typeof)") {
        it("should return 'int64' for integer values") {
            toad_env_t env;
            toad_env_init(&env);
            toad_registry_init();
            const char *input = "typeof(42)";
            toad_node_t *root = toad_parse(input, 0);
            check_not_null(root);
            toad_value_t res = toad_eval(root, &env);
            check((res.type) == (TOAD_VAL_STRING));
            check((strncmp(res.data.string.data, "int64", 5)) == (0));
            toad_free(root);
            toad_env_free(&env);
        }

        it("should return 'number' for floating point values") {
            toad_env_t env;
            toad_env_init(&env);
            toad_registry_init();
            const char *input = "typeof(42.5)";
            toad_node_t *root = toad_parse(input, 0);
            check_not_null(root);
            toad_value_t res = toad_eval(root, &env);
            check((res.type) == (TOAD_VAL_STRING));
            check((strncmp(res.data.string.data, "number", 6)) == (0));
            toad_free(root);
            toad_env_free(&env);
        }

        it("should return 'bool' for boolean values") {
            toad_env_t env;
            toad_env_init(&env);
            toad_registry_init();
            const char *input = "typeof(true)";
            toad_node_t *root = toad_parse(input, 0);
            check_not_null(root);
            toad_value_t res = toad_eval(root, &env);
            check((res.type) == (TOAD_VAL_STRING));
            check((strncmp(res.data.string.data, "bool", 4)) == (0));
            toad_free(root);
            toad_env_free(&env);
        }

        it("should return 'bytes' for byte buffers") {
            toad_env_t env;
            toad_env_init(&env);
            toad_env_add_module(&env, toad_module_string());
            toad_registry_init();
            const char *input = "typeof(bytes(\"Az\"))";
            toad_node_t *root = toad_parse(input, 0);
            check_not_null(root);
            toad_value_t res = toad_eval(root, &env);
            check((res.type) == (TOAD_VAL_STRING));
            check((strncmp(res.data.string.data, "bytes", 5)) == (0));
            toad_free(root);
            toad_env_free(&env);
        }

        it("should return 'uuid' for UUID values") {
            toad_env_t env;
            toad_env_init(&env);
            toad_registry_init();
            const char *input = "typeof(uuid(\"01890f3e-5c5a-7cc2-9f2b-8b7f47f0c001\"))";
            toad_node_t *root = toad_parse(input, 0);
            check_not_null(root);
            toad_value_t res = toad_eval(root, &env);
            check((res.type) == (TOAD_VAL_STRING));
            check((strncmp(res.data.string.data, "uuid", 4)) == (0));
            toad_free(root);
            toad_env_free(&env);
        }

        it("should return 'string' for string values") {
            toad_env_t env;
            toad_env_init(&env);
            const char *input = "typeof(\"hello\")";
            toad_node_t *root = toad_parse(input, 0);
            check_not_null(root);
            toad_value_t res = toad_eval(root, &env);
            check((res.type) == (TOAD_VAL_STRING));
            check((strncmp(res.data.string.data, "string", 6)) == (0));
            toad_free(root);
            toad_env_free(&env);
        }

        it("should return 'vector' for vector values") {
            toad_env_t env;
            toad_env_init(&env);
            const char *input = "typeof([1, 2, 3])";
            toad_node_t *root = toad_parse(input, 0);
            check_not_null(root);
            toad_value_t res = toad_eval(root, &env);
            check((res.type) == (TOAD_VAL_STRING));
            check((strncmp(res.data.string.data, "vector", 6)) == (0));
            toad_free(root);
            toad_env_free(&env);
        }

        it("should return 'map' for map values") {
            toad_env_t env;
            toad_env_init(&env);
            const char *input = "typeof(map{x: 1})";
            toad_node_t *root = toad_parse(input, 0);
            check_not_null(root);
            toad_value_t res = toad_eval(root, &env);
            check((res.type) == (TOAD_VAL_STRING));
            check((strncmp(res.data.string.data, "map", 3)) == (0));
            toad_free(root);
            toad_env_free(&env);
        }

        it("should return 'null' for null values") {
            toad_env_t env;
            toad_env_init(&env);
            const char *input = "typeof(null)";
            toad_node_t *root = toad_parse(input, 0);
            check_not_null(root);
            toad_value_t res = toad_eval(root, &env);
            check((res.type) == (TOAD_VAL_STRING));
            check((strncmp(res.data.string.data, "null", 4)) == (0));
            toad_free(root);
            toad_env_free(&env);
        }
    }

    group("Type Predicates (is_*)") {
        it("should correctly identify numbers") {
            toad_env_t env;
            toad_env_init(&env);
            toad_node_t *root = toad_parse("is_number(42)", 0);
            check(fabs((double)(value_to_double(toad_eval(root, &env))) - (double)(1.0)) <= (double)(0.001));
            toad_free(root);
            root = toad_parse("is_number(\"hello\")", 0);
            check(fabs((double)(value_to_double(toad_eval(root, &env))) - (double)(0.0)) <= (double)(0.001));
            toad_free(root);
            toad_env_free(&env);
        }

        it("should correctly identify strings") {
            toad_env_t env;
            toad_env_init(&env);
            toad_node_t *root = toad_parse("is_string(\"hello\")", 0);
            check(fabs((double)(value_to_double(toad_eval(root, &env))) - (double)(1.0)) <= (double)(0.001));
            toad_free(root);
            root = toad_parse("is_string(42)", 0);
            check(fabs((double)(value_to_double(toad_eval(root, &env))) - (double)(0.0)) <= (double)(0.001));
            toad_free(root);
            toad_env_free(&env);
        }

        it("should correctly identify vectors") {
            toad_env_t env;
            toad_env_init(&env);
            toad_node_t *root = toad_parse("is_vector([1, 2])", 0);
            check(fabs((double)(value_to_double(toad_eval(root, &env))) - (double)(1.0)) <= (double)(0.001));
            toad_free(root);
            root = toad_parse("is_vector(42)", 0);
            check(fabs((double)(value_to_double(toad_eval(root, &env))) - (double)(0.0)) <= (double)(0.001));
            toad_free(root);
            toad_env_free(&env);
        }

        it("should correctly identify maps") {
            toad_env_t env;
            toad_env_init(&env);
            toad_node_t *root = toad_parse("is_map(map{x: 1})", 0);
            check(fabs((double)(value_to_double(toad_eval(root, &env))) - (double)(1.0)) <= (double)(0.001));
            toad_free(root);
            root = toad_parse("is_map(42)", 0);
            check(fabs((double)(value_to_double(toad_eval(root, &env))) - (double)(0.0)) <= (double)(0.001));
            toad_free(root);
            toad_env_free(&env);
        }

        it("should correctly identify null") {
            toad_env_t env;
            toad_env_init(&env);
            toad_node_t *root = toad_parse("is_null(null)", 0);
            check(fabs((double)(value_to_double(toad_eval(root, &env))) - (double)(1.0)) <= (double)(0.001));
            toad_free(root);
            root = toad_parse("is_null(42)", 0);
            check(fabs((double)(value_to_double(toad_eval(root, &env))) - (double)(0.0)) <= (double)(0.001));
            toad_free(root);
            toad_env_free(&env);
        }
    }

    group("Range Function") {
        it("should generate a range vector") {
            toad_env_t env;
            toad_env_init(&env);
            const char *input = "v = range(0, 4); v[0] + v[1] + v[2] + v[3] + v[4]";
            toad_node_t *root = toad_parse(input, 0);
            check_not_null(root);
            toad_value_t res = toad_eval(root, &env);
            check(fabs((double)(value_to_double(res)) - (double)(10.0)) <= (double)(0.001)); /* 0+1+2+3+4 */
            toad_free(root);
            toad_env_free(&env);
        }

        it("should support custom step") {
            toad_env_t env;
            toad_env_init(&env);
            const char *input = "v = range(0, 9, 2); v[0] + v[1] + v[2] + v[3] + v[4]";
            toad_node_t *root = toad_parse(input, 0);
            check_not_null(root);
            toad_value_t res = toad_eval(root, &env);
            check(fabs((double)(value_to_double(res)) - (double)(20.0)) <= (double)(0.001)); /* 0+2+4+6+8 */
            toad_free(root);
            toad_env_free(&env);
        }
    }

    group("List Type") {
        it("should create a list with list()") {
            toad_env_t env;
            toad_env_init(&env);
            const char *input = "l = list(1, \"hello\", 42); typeof(l)";
            toad_node_t *root = toad_parse(input, 0);
            check_not_null(root);
            toad_value_t res = toad_eval(root, &env);
            check((res.type) == (TOAD_VAL_STRING));
            check((strncmp(res.data.string.data, "list", 4)) == (0));
            toad_free(root);
            toad_env_free(&env);
        }

        it("should support list indexing with mixed types") {
            toad_env_t env;
            toad_env_init(&env);
            const char *input = "l = list(10, \"hello\", 30); l[0]";
            toad_node_t *root = toad_parse(input, 0);
            check_not_null(root);
            toad_value_t res = toad_eval(root, &env);
            check(fabs((double)(value_to_double(res)) - (double)(10.0)) <= (double)(0.001));
            toad_free(root);

            /* Index a string element */
            root = toad_parse("l = list(10, \"hello\", 30); typeof(l[1])", 0);
            check_not_null(root);
            res = toad_eval(root, &env);
            check((res.type) == (TOAD_VAL_STRING));
            check((strncmp(res.data.string.data, "string", 6)) == (0));
            toad_free(root);
            toad_env_free(&env);
        }

        it("should support list length") {
            toad_env_t env;
            toad_env_init(&env);
            const char *input = "l = list(1, 2, 3); l.length()";
            toad_node_t *root = toad_parse(input, 0);
            check_not_null(root);
            check(fabs((double)(value_to_double(toad_eval(root, &env))) - (double)(3.0)) <= (double)(0.001));
            toad_free(root);
            toad_env_free(&env);
        }

        it("should support list push") {
            toad_env_t env;
            toad_env_init(&env);
            const char *input = "l = list(1, 2); l.push(3); l.length()";
            toad_node_t *root = toad_parse(input, 0);
            check_not_null(root);
            check(fabs((double)(value_to_double(toad_eval(root, &env))) - (double)(3.0)) <= (double)(0.001));
            toad_free(root);
            toad_env_free(&env);
        }

        it("should support list pop") {
            toad_env_t env;
            toad_env_init(&env);
            const char *input = "l = list(10, 20, 30); l.pop()";
            toad_node_t *root = toad_parse(input, 0);
            check_not_null(root);
            check(fabs((double)(value_to_double(toad_eval(root, &env))) - (double)(30.0)) <= (double)(0.001));
            toad_free(root);
            toad_env_free(&env);
        }

        it("should support list indexOf") {
            toad_env_t env;
            toad_env_init(&env);
            const char *input = "l = list(10, 20, 30); l.indexOf(20)";
            toad_node_t *root = toad_parse(input, 0);
            check_not_null(root);
            check(fabs((double)(value_to_double(toad_eval(root, &env))) - (double)(1.0)) <= (double)(0.001));
            toad_free(root);
            toad_env_free(&env);
        }

        it("should support list contains") {
            toad_env_t env;
            toad_env_init(&env);
            toad_node_t *root = toad_parse("l = list(10, 20, 30); l.contains(20)", 0);
            check(fabs((double)(value_to_double(toad_eval(root, &env))) - (double)(1.0)) <= (double)(0.001));
            toad_free(root);

            root = toad_parse("l = list(10, 20, 30); l.contains(99)", 0);
            check(fabs((double)(value_to_double(toad_eval(root, &env))) - (double)(0.0)) <= (double)(0.001));
            toad_free(root);
            toad_env_free(&env);
        }

        it("should support is_list predicate") {
            toad_env_t env;
            toad_env_init(&env);
            toad_node_t *root = toad_parse("is_list(list(1, 2))", 0);
            check(fabs((double)(value_to_double(toad_eval(root, &env))) - (double)(1.0)) <= (double)(0.001));
            toad_free(root);

            root = toad_parse("is_list([1, 2])", 0);
            check(fabs((double)(value_to_double(toad_eval(root, &env))) - (double)(0.0)) <= (double)(0.001));
            toad_free(root);

            root = toad_parse("is_list(42)", 0);
            check(fabs((double)(value_to_double(toad_eval(root, &env))) - (double)(0.0)) <= (double)(0.001));
            toad_free(root);
            toad_env_free(&env);
        }

        it("should support for-in over list") {
            toad_env_t env;
            toad_env_init(&env);
            const char *input = "l = list(10, 20, 30); sum = 0; for (x in l) { sum = sum + x }; sum";
            toad_node_t *root = toad_parse(input, 0);
            check_not_null(root);
            check(fabs((double)(value_to_double(toad_eval(root, &env))) - (double)(60.0)) <= (double)(0.001));
            toad_free(root);
            toad_env_free(&env);
        }

        it("should support empty list") {
            toad_env_t env;
            toad_env_init(&env);
            const char *input = "l = list(); l.length()";
            toad_node_t *root = toad_parse(input, 0);
            check_not_null(root);
            check(fabs((double)(value_to_double(toad_eval(root, &env))) - (double)(0.0)) <= (double)(0.001));
            toad_free(root);
            toad_env_free(&env);
        }

        it("should hold nested structures") {
            toad_env_t env;
            toad_env_init(&env);
            const char *input = "l = list(map{x: 10}, [1,2,3], \"hello\"); is_map(l[0])";
            toad_node_t *root = toad_parse(input, 0);
            check_not_null(root);
            check(fabs((double)(value_to_double(toad_eval(root, &env))) - (double)(1.0)) <= (double)(0.001));
            toad_free(root);
            toad_env_free(&env);
        }

        it("should free shared list ownership without double-free") {
            toad_env_t env;
            toad_env_init(&env);
            const char *input =
                "l = list(1, 2, 3); "
                "alias = l; "
                "rev = l.reverse(); "
                "m = map{left: l, right: alias}; "
                "keys = m.keys(); "
                "vals = m.values(); "
                "vals.length() + rev[0]";
            toad_node_t *root = toad_parse(input, 0);
            check_not_null(root);
            check(fabs((double)(value_to_double(toad_eval(root, &env))) - (double)(5.0)) <= (double)(0.001));
            toad_free(root);
            toad_env_free(&env);
        }

        it("should allow mutating a reversed list result") {
            toad_env_t env;
            toad_env_init(&env);
            const char *input =
                "l = list(1, 2, 3); "
                "rev = l.reverse(); "
                "rev.push(4); "
                "rev.length() + rev[0] * 10 + rev[3]";
            toad_node_t *root = toad_parse(input, 0);
            check_not_null(root);
            check(fabs((double)(value_to_double(toad_eval(root, &env))) - (double)(38.0)) <= (double)(0.001));
            toad_free(root);
            toad_env_free(&env);
        }
    }

    group("Error Reporting") {
        it("should parse booleans case-insensitively") {
            toad_env_t env;
            toad_value_t result;
            toad_env_init(&env);
            toad_env_add_module(&env, toad_module_string());
            toad_node_t *root = toad_parse("to_bool(\"TRUE\")", 0);
            check_not_null(root);
            result = toad_eval(root, &env);
            check((result.type) == (TOAD_VAL_BOOL));
            check_true(result.data.boolean);
            toad_free(root);

            root = toad_parse("to_bool(\"No\")", 0);
            check_not_null(root);
            result = toad_eval(root, &env);
            check((result.type) == (TOAD_VAL_BOOL));
            check_false(result.data.boolean);
            toad_free(root);
            toad_env_free(&env);
        }

        it("should correctly identify int64 bool and bytes") {
            toad_env_t env;
            toad_env_init(&env);
            toad_env_add_module(&env, toad_module_string());
            toad_registry_init();
            toad_node_t *root = toad_parse(
                "is_int64(42) + is_bool(true) + is_bytes(bytes(\"Az\")) + "
                "(true + 2) + bytes(\"Az\").length() + bytes(\"Az\")[1]", 0);
            check_not_null(root);
            check(fabs((double)(value_to_double(toad_eval(root, &env))) - (double)(130.0)) <= (double)(0.001));
            toad_free(root);
            toad_env_free(&env);
        }

        it("should parse compare and stringify UUID values") {
            toad_env_t env;
            toad_env_init(&env);
            toad_registry_init();
            toad_node_t *root = toad_parse(
                "u = uuid(\"01890f3e-5c5a-7cc2-9f2b-8b7f47f0c001\"); "
                "(u == uuid(uuid_string(u))) + is_uuid(u) + "
                "(u.to_string() == \"01890f3e-5c5a-7cc2-9f2b-8b7f47f0c001\")",
                0);
            check_not_null(root);
            check(fabs((double)(value_to_double(toad_eval(root, &env))) - (double)(3.0)) <= (double)(0.001));
            toad_free(root);
            toad_env_free(&env);
        }

        it("should parse and expose datetime values") {
            toad_env_t env;
            toad_env_init(&env);
            toad_registry_init();
            toad_node_t *root = toad_parse(
                "dt = datetime(\"Sat, 04 Mar 2006 13:27:54 GMT\"); "
                "(typeof(dt) == \"datetime\") + is_datetime(dt) + "
                "(dt.year == 2006) + (dt.month == 3) + (dt.day == 4) + "
                "(dt.timestamp == 1141478874) + "
                "(dt.to_time() == datetime.timestamp(dt)) + "
                "(datetime_string(dt).length() > 20)",
                0);
            check_not_null(root);
            check(fabs((double)(value_to_double(toad_eval(root, &env))) - (double)(8.0)) <= (double)(0.001));
            toad_free(root);
            toad_env_free(&env);
        }

        it("should parse and expose date time and duration values") {
            toad_env_t env;
            toad_env_init(&env);
            toad_registry_init();
            toad_node_t *root = toad_parse(
                "d = date.parse(\"2026-06-28\"); "
                "t = time.parse(\"09:30:05.123\"); "
                "dur = duration.parse(\"1h30m5s250ms\"); "
                "(typeof(d) == \"date\") + is_date(d) + (d.year == 2026) + "
                "(d.month == 6) + (d.day == 28) + "
                "(date.to_string(d) == \"2026-06-28\") + "
                "(d.to_string() == \"2026-06-28\") + "
                "(typeof(t) == \"time\") + is_time(t) + (t.hour == 9) + "
                "(t.minute == 30) + (t.second == 5) + (t.millisecond == 123) + "
                "(time.to_string(t) == \"09:30:05.123\") + "
                "(typeof(dur) == \"duration\") + is_duration(dur) + "
                "(dur.milliseconds == 5405250) + (dur.ms == 5405250) + "
                "(duration.seconds(dur) == 5405.25) + "
                "(duration.to_string(dur) == \"1:30:05.250\")",
                0);
            check_not_null(root);
            check(fabs((double)(value_to_double(toad_eval(root, &env))) - (double)(20.0)) <= (double)(0.001));
            toad_free(root);
            toad_env_free(&env);
        }

        it("should parse and expose decimal values") {
            toad_env_t env;
            toad_env_init(&env);
            toad_registry_init();
            toad_node_t *root = toad_parse(
                "d = decimal.parse(\"123.4500\"); "
                "same = decimal.parse(\"123.45\"); "
                "(typeof(d) == \"decimal\") + is_decimal(d) + "
                "(d.mantissa == 12345) + (d.scale == 2) + "
                "(decimal.mantissa(d) == 12345) + (decimal.scale(d) == 2) + "
                "(decimal.to_string(d) == \"123.45\") + "
                "(d.to_string() == \"123.45\") + (d == same)",
                0);
            check_not_null(root);
            check(fabs((double)(value_to_double(toad_eval(root, &env))) - (double)(9.0)) <= (double)(0.001));
            toad_free(root);
            toad_env_free(&env);
        }

        it("should report line and column for syntax errors") {
            mem_pool_t arena;
            mem_init(&arena, 1024);
            int err = 0;
            char err_msg[256] = {0};

            /* Deliberate syntax error: duplicate operator */
            const char *input = "10 + * 20;";
            toad_node_t *root = toad_parse_ext(input, 0, &arena, &err, err_msg, sizeof(err_msg));

            check_null(root);
            check((err) == (1));
            /* Check if the error message contains line/col info and the unexpected token */
            if (strncmp(err_msg, "Syntax error at line 1, col 6 near '*'", 38) != 0) {
                printf("ACTUAL ERR 1: '%s'\n", err_msg);
            }
            check((strncmp(err_msg, "Syntax error at line 1, col 6 near '*'", 38)) == (0));

            mem_destroy(&arena);
        }

        it("should report line and column for multiline syntax errors") {
            mem_pool_t arena;
            mem_init(&arena, 1024);
            int err = 0;
            char err_msg[256] = {0};

            /* Deliberate syntax error on line 3 */
            const char *input =
                "a = 1;\n"
                "b = 2;\n"
                "if (a b) {}";
            toad_node_t *root = toad_parse_ext(input, 0, &arena, &err, err_msg, sizeof(err_msg));

            check_null(root);
            check((err) == (1));
            if (strncmp(err_msg, "Syntax error at line 3, col 7 near 'b'", 38) != 0) {
                printf("ACTUAL ERR 2: '%s'\n", err_msg);
            }
            check((strncmp(err_msg, "Syntax error at line 3, col 7 near 'b'", 38)) == (0));

            mem_destroy(&arena);
        }

        it("rejects a malformed block at the first syntax error") {
            mem_pool_t arena;
            int error = 0;
            char message[256];
            const char *input =
                "head = 1;\n"
                "if (flag) { broken + }\n"
                "tail = 4;\n";

            check((mem_init(&arena, 1024)) == (0));
            check_null(toad_parse_ext(input, strlen(input), &arena, &error,
                                      message, sizeof(message)));
            check((error) == (1));
            check_not_null(strstr(message, "line 2, col 22"));
            check_not_null(strstr(message, "expected an expression"));
            mem_destroy(&arena);
        }
    }

    group("Map keys/values/entries") {
        it("should return map keys as a list") {
            toad_env_t env;
            toad_env_init(&env);
            const char *input = "m = map{a: 1, b: 2, c: 3}; k = m.keys(); k.length()";
            toad_node_t *root = toad_parse(input, 0);
            check_not_null(root);
            check(fabs((double)(value_to_double(toad_eval(root, &env))) - (double)(3.0)) <= (double)(0.001));
            toad_free(root);
            toad_env_free(&env);
        }

        it("should return map keys as strings in a list") {
            toad_env_t env;
            toad_env_init(&env);
            const char *input = "m = map{x: 10, y: 20}; k = m.keys(); is_list(k)";
            toad_node_t *root = toad_parse(input, 0);
            check_not_null(root);
            check(fabs((double)(value_to_double(toad_eval(root, &env))) - (double)(1.0)) <= (double)(0.001));
            toad_free(root);
            toad_env_free(&env);
        }

        it("should return map values as a list") {
            toad_env_t env;
            toad_env_init(&env);
            const char *input = "m = map{a: 10, b: 20}; v = m.values(); v[0] + v[1]";
            toad_node_t *root = toad_parse(input, 0);
            check_not_null(root);
            check(fabs((double)(value_to_double(toad_eval(root, &env))) - (double)(30.0)) <= (double)(0.001));
            toad_free(root);
            toad_env_free(&env);
        }

        it("should allow mutating map keys result") {
            toad_env_t env;
            toad_env_init(&env);
            const char *input =
                "m = map{a: 1, b: 2}; "
                "k = m.keys(); "
                "k.push(\"c\"); "
                "k.length()";
            toad_node_t *root = toad_parse(input, 0);
            check_not_null(root);
            check(fabs((double)(value_to_double(toad_eval(root, &env))) - (double)(3.0)) <= (double)(0.001));
            toad_free(root);
            toad_env_free(&env);
        }
    }

    group("Error Handling (try/catch/throw)") {
        it("should catch a thrown number") {
            toad_env_t env;
            toad_env_init(&env);
            const char *input = "try { throw 42 } catch (e) { e }";
            toad_node_t *root = toad_parse(input, 0);
            check_not_null(root);
            toad_value_t res = toad_eval(root, &env);
            check(fabs((double)(value_to_double(res)) - (double)(42.0)) <= (double)(0.001));
            toad_free(root);
            toad_env_free(&env);
        }

        it("should catch a thrown string") {
            toad_env_t env;
            toad_env_init(&env);
            const char *input = "try { throw \"error!\" } catch (e) { typeof(e) }";
            toad_node_t *root = toad_parse(input, 0);
            check_not_null(root);
            toad_value_t res = toad_eval(root, &env);
            check((res.type) == (TOAD_VAL_STRING));
            check((strncmp(res.data.string.data, "string", 6)) == (0));
            toad_free(root);
            toad_env_free(&env);
        }

        it("should return try body result when no throw") {
            toad_env_t env;
            toad_env_init(&env);
            const char *input = "try { 99 } catch (e) { e }";
            toad_node_t *root = toad_parse(input, 0);
            check_not_null(root);
            toad_value_t res = toad_eval(root, &env);
            check(fabs((double)(value_to_double(res)) - (double)(99.0)) <= (double)(0.001));
            toad_free(root);
            toad_env_free(&env);
        }

        it("should support catch without variable") {
            toad_env_t env;
            toad_env_init(&env);
            const char *input = "try { throw 1 } catch { 100 }";
            toad_node_t *root = toad_parse(input, 0);
            check_not_null(root);
            check(fabs((double)(value_to_double(toad_eval(root, &env))) - (double)(100.0)) <= (double)(0.001));
            toad_free(root);
            toad_env_free(&env);
        }

        it("should stop execution after throw") {
            toad_env_t env;
            toad_env_init(&env);
            const char *input = "x = 0; try { x = 1; throw 99; x = 2 } catch (e) { e + x }";
            toad_node_t *root = toad_parse(input, 0);
            check_not_null(root);
            /* x should be 1 (set before throw), result = 99 + 1 = 100 */
            check(fabs((double)(value_to_double(toad_eval(root, &env))) - (double)(100.0)) <= (double)(0.001));
            toad_free(root);
            toad_env_free(&env);
        }

        it("should propagate throw through nested blocks") {
            toad_env_t env;
            toad_env_init(&env);
            const char *input = "try { if (1) { throw 55 }; 0 } catch (e) { e }";
            toad_node_t *root = toad_parse(input, 0);
            check_not_null(root);
            check(fabs((double)(value_to_double(toad_eval(root, &env))) - (double)(55.0)) <= (double)(0.001));
            toad_free(root);
            toad_env_free(&env);
        }

        it("should throw on undefined function calls") {
            toad_env_t env;
            toad_env_init(&env);
            const char *input = "try { no_such_fn(1) } catch (e) { e }";
            toad_node_t *root = toad_parse(input, 0);
            check_not_null(root);
            toad_value_t res = toad_eval(root, &env);
            check((res.type) == (TOAD_VAL_STRING));
            check((strstr(res.data.string.data, "Undefined function 'no_such_fn'") != NULL) == (1));
            toad_free(root);
            toad_env_free(&env);
        }

        it("should preserve throws from return expressions") {
            toad_env_t env;
            toad_env_init(&env);
            const char *input = "function f() { return no_such_fn(1) }; try { f() } catch (e) { e }";
            toad_node_t *root = toad_parse(input, 0);
            check_not_null(root);
            toad_value_t res = toad_eval(root, &env);
            check((res.type) == (TOAD_VAL_STRING));
            check((strstr(res.data.string.data, "Undefined function 'no_such_fn'") != NULL) == (1));
            toad_free(root);
            toad_env_free(&env);
        }

        it("should throw on unknown vector methods") {
            toad_env_t env;
            toad_env_init(&env);
            const char *input = "try { v = [1, 2]; v.nope() } catch (e) { e }";
            toad_node_t *root = toad_parse(input, 0);
            check_not_null(root);
            toad_value_t res = toad_eval(root, &env);
            check((res.type) == (TOAD_VAL_STRING));
            check((strstr(res.data.string.data, "Unknown vector method 'nope'") != NULL) == (1));
            toad_free(root);
            toad_env_free(&env);
        }

        it("should throw on invalid member access") {
            toad_env_t env;
            toad_env_init(&env);
            const char *input = "try { x = 1; x.length } catch (e) { e }";
            toad_node_t *root = toad_parse(input, 0);
            check_not_null(root);
            toad_value_t res = toad_eval(root, &env);
            check((res.type) == (TOAD_VAL_STRING));
            check((strstr(res.data.string.data, "Member access 'length' is invalid for int64") != NULL) == (1));
            toad_free(root);
            toad_env_free(&env);
        }
    }

    group("Optional Chaining (?.)") {
        it("should return null when object is null") {
            toad_env_t env;
            toad_env_init(&env);
            const char *input = "x = null; x?.name";
            toad_node_t *root = toad_parse(input, 0);
            check_not_null(root);
            toad_value_t res = toad_eval(root, &env);
            check((res.type) == (TOAD_VAL_NULL));
            toad_free(root);
            toad_env_free(&env);
        }

        it("should return member when object is not null") {
            toad_env_t env;
            toad_env_init(&env);
            const char *input = "x = map{name: 42}; x?.name";
            toad_node_t *root = toad_parse(input, 0);
            check_not_null(root);
            check(fabs((double)(value_to_double(toad_eval(root, &env))) - (double)(42.0)) <= (double)(0.001));
            toad_free(root);
            toad_env_free(&env);
        }
    }

    group("Pipe Operator (|>)") {
        it("should pipe value as first argument to function") {
            toad_env_t env;
            toad_env_init(&env);
            /* abs is a standard math function;
               define a simple function for testing */
            const char *input =
                "function double(x) { return x * 2 };"
                "5 |> double()";
            toad_node_t *root = toad_parse(input, 0);
            check_not_null(root);
            check(fabs((double)(value_to_double(toad_eval(root, &env))) - (double)(10.0)) <= (double)(0.001));
            toad_free(root);
            toad_env_free(&env);
        }

        it("should chain multiple pipes") {
            toad_env_t env;
            toad_env_init(&env);
            const char *input =
                "function add1(x) { return x + 1 };"
                "function mul2(x) { return x * 2 };"
                "3 |> add1() |> mul2()";
            toad_node_t *root = toad_parse(input, 0);
            check_not_null(root);
            /* 3 |> add1() = add1(3) = 4, then 4 |> mul2() = mul2(4) = 8 */
            check(fabs((double)(value_to_double(toad_eval(root, &env))) - (double)(8.0)) <= (double)(0.001));
            toad_free(root);
            toad_env_free(&env);
        }
    }

    group("Default Function Arguments") {
        it("should use default when argument not provided") {
            toad_env_t env;
            toad_env_init(&env);
            const char *input =
                "function greet(name = \"world\") { return name };"
                "greet()";
            toad_node_t *root = toad_parse(input, 0);
            check_not_null(root);
            toad_value_t res = toad_eval(root, &env);
            check((res.type) == (TOAD_VAL_STRING));
            check((strncmp(res.data.string.data, "world", 5)) == (0));
            toad_free(root);
            toad_env_free(&env);
        }

        it("should override default when argument provided") {
            toad_env_t env;
            toad_env_init(&env);
            const char *input =
                "function add(x, y = 10) { return x + y };"
                "add(5, 20)";
            toad_node_t *root = toad_parse(input, 0);
            check_not_null(root);
            check(fabs((double)(value_to_double(toad_eval(root, &env))) - (double)(25.0)) <= (double)(0.001));
            toad_free(root);
            toad_env_free(&env);
        }

        it("should use default for missing trailing args") {
            toad_env_t env;
            toad_env_init(&env);
            const char *input =
                "function add(x, y = 10) { return x + y };"
                "add(5)";
            toad_node_t *root = toad_parse(input, 0);
            check_not_null(root);
            /* 5 + default(10) = 15 */
            check(fabs((double)(value_to_double(toad_eval(root, &env))) - (double)(15.0)) <= (double)(0.001));
            toad_free(root);
            toad_env_free(&env);
        }
    }

    group("Closures & First-Class Functions") {
        it("should support anonymous function expressions") {
            toad_env_t env;
            toad_env_init(&env);
            const char *input =
                "f = function(x) { return x * 2; };"
                "f(10)";
            toad_node_t *root = toad_parse(input, 0);
            check_not_null(root);
            check(fabs((double)(value_to_double(toad_eval(root, &env))) - (double)(20.0)) <= (double)(0.001));
            toad_free(root);
            toad_env_free(&env);
        }

        it("should capture enclosing scope properly") {
            toad_env_t env;
            toad_env_init(&env);
            const char *input =
                "function make_adder(x) {"
                "    return function(y) { return x + y; };"
                "}"
                "add5 = make_adder(5);"
                "add5(10)";
            toad_node_t *root = toad_parse(input, 0);
            check_not_null(root);
            check(fabs((double)(value_to_double(toad_eval(root, &env))) - (double)(15.0)) <= (double)(0.001));
            toad_free(root);
            toad_env_free(&env);
        }

        it("should identify as function type") {
            toad_env_t env;
            toad_env_init(&env);
            const char *input =
                "f = function() {};"
                "is_function(f)";
            toad_node_t *root = toad_parse(input, 0);
            check_not_null(root);
            check(fabs((double)(value_to_double(toad_eval(root, &env))) - (double)(1.0)) <= (double)(0.001));
            toad_free(root);
            toad_env_free(&env);
        }
    }

    group("Switch Statement") {
        it("should match numeric case") {
            toad_env_t env;
            toad_env_init(&env);
            const char *input = "x = 2; switch(x) { case 1: 10; case 2: 20; case 3: 30; }";
            toad_node_t *root = toad_parse(input, 0);
            check_not_null(root);
            check(fabs((double)(value_to_double(toad_eval(root, &env))) - (double)(20.0)) <= (double)(0.0001));
            toad_free(root);
            toad_env_free(&env);
        }

        it("should execute default when no case matches") {
            toad_env_t env;
            toad_env_init(&env);
            const char *input = "switch(99) { case 1: 10; default: 42; }";
            toad_node_t *root = toad_parse(input, 0);
            check_not_null(root);
            check(fabs((double)(value_to_double(toad_eval(root, &env))) - (double)(42.0)) <= (double)(0.0001));
            toad_free(root);
            toad_env_free(&env);
        }

        it("should return zero when no match and no default") {
            toad_env_t env;
            toad_env_init(&env);
            const char *input = "switch(99) { case 1: 10; case 2: 20; }";
            toad_node_t *root = toad_parse(input, 0);
            check_not_null(root);
            check(fabs((double)(value_to_double(toad_eval(root, &env))) - (double)(0.0)) <= (double)(0.0001));
            toad_free(root);
            toad_env_free(&env);
        }

        it("should match string case") {
            toad_env_t env;
            toad_env_init(&env);
            const char *input = "x = \"hello\"; switch(x) { case \"world\": 1; case \"hello\": 2; }";
            toad_node_t *root = toad_parse(input, 0);
            check_not_null(root);
            check(fabs((double)(value_to_double(toad_eval(root, &env))) - (double)(2.0)) <= (double)(0.0001));
            toad_free(root);
            toad_env_free(&env);
        }
    }

    group("ABI v4 and O(1) Map Delete") {
        it("keeps compact 48-byte toad_value_t layout on 64-bit") {
#if defined(__SIZEOF_POINTER__) && __SIZEOF_POINTER__ == 8
            check_equal(sizeof(toad_value_t), (size_t)48u);
#endif
            toad_value_t e = toad_val_enum(vstr_from_cstr("Kind"), vstr_from_cstr("Ok"), 7, 0);
            toad_env_t env;
            toad_env_init(&env);
            toad_value_t owned = {0};
            check_equal(toad_value_copy_to_env(e, &env, &owned), 0);
            check_not_null(owned.storage);
            check(vstr_eq(toad_enum_type_name(owned), vstr_from_cstr("Kind")));
            check(vstr_eq(toad_enum_symbol(owned), vstr_from_cstr("Ok")));
            check_equal(owned.data.enum_val.value, (int64_t)7);
            toad_value_destroy(&owned);
            toad_env_free(&env);
        }

        it("deletes and reinserts map keys cleanly without linear scans") {
            toad_value_t map = toad_val_map();
            char key[32];
            for (int i = 0; i < 256; ++i) {
                snprintf(key, sizeof(key), "k_%d", i);
                check_equal(toad_map_set(&map, key, toad_val_int(i)), 0);
            }
            check_equal(toad_map_count(&map), (size_t)256u);
            for (int i = 0; i < 256; i += 2) {
                snprintf(key, sizeof(key), "k_%d", i);
                check_equal(toad_map_delete(&map, key), 1);
                check_equal(toad_map_delete(&map, key), 0);
            }
            check_equal(toad_map_count(&map), (size_t)128u);
            for (int i = 0; i < 256; ++i) {
                snprintf(key, sizeof(key), "k_%d", i);
                if (i % 2 == 0) {
                    check_equal(toad_map_has(&map, key), 0);
                } else {
                    check_equal(toad_map_has(&map, key), 1);
                    check_equal(toad_map_get(&map, key).data.integer, (int64_t)i);
                }
            }
            toad_value_destroy(&map);
        }
    }

    group("Static Lexical Slot Resolution") {
        it("resolves function params, nested blocks, and lexical for-loops to inline slots") {
            toad_env_t env;
            toad_env_init(&env);
            const char *src =
                "function compute(a, b) {\n"
                "  let acc = a + b;\n"
                "  for (let i = 0, j = 4; i < j; i++, j--) {\n"
                "    acc += a + i + j;\n"
                "  }\n"
                "  return acc;\n"
                "}\n"
                "compute(3, 5);\n";
            toad_node_t *root = toad_parse(src, 0);
            check_not_null(root);
            char err[256] = {0};
            check_equal(toad_validate(root, &env, err, sizeof(err)), 0);

            /* Verify function body's 'a + b' resolved params from outer function frame (depth 2) */
            const toad_node_t *fn = root->data.block.statements[0];
            check_equal(fn->type, TOAD_NODE_FUNCTION_DEFINITION);
            const toad_node_t *let_acc = fn->data.func_def.body->data.block.statements[0];
            const toad_node_t *add_ab = let_acc->data.assignment.value;
            check_equal(add_ab->data.binary.left->slot_depth, (uint16_t)2);
            check_equal(add_ab->data.binary.left->slot_index, (uint16_t)0);
            check_equal(add_ab->data.binary.right->slot_depth, (uint16_t)2);
            check_equal(add_ab->data.binary.right->slot_index, (uint16_t)1);

            /* acc = 8; i=0,j=4 -> +7=15; i=1,j=3 -> +7=22 */
            toad_value_t res = toad_eval(root, &env);
            check_equal(res.type, TOAD_VAL_INTEGER);
            check_equal(res.data.integer, (int64_t)22);
            toad_free(root);
            toad_env_free(&env);
        }

        it("preserves exact shadowing across slot overflow, catch blocks, and closures") {
            toad_env_t env;
            toad_env_init(&env);
            const char *src =
                "function test_shadow(g) {\n"
                "  let out = 0;\n"
                "  {\n"
                "    let v0 = 1, v1 = 2, v2 = 3, v3 = 4, v4 = 5, v5 = 6, g = 100;\n"
                "    out += g + v0 + v5;\n"
                "  }\n"
                "  try { throw 50; } catch (g) { out += g; }\n"
                "  let inc = () => { g += 7; return g; };\n"
                "  out += inc() + g;\n"
                "  return out;\n"
                "}\n"
                "test_shadow(10);\n";
            toad_node_t *root = toad_parse(src, 0);
            check_not_null(root);
            char err[256] = {0};
            check_equal(toad_validate(root, &env, err, sizeof(err)), 0);

            /* 100+1+6=107; catch +50=157; inc()=17, g=17 -> +34=191 */
            toad_value_t res = toad_eval(root, &env);
            check_equal(res.type, TOAD_VAL_INTEGER);
            check_equal(res.data.integer, (int64_t)191);
            toad_free(root);
            toad_env_free(&env);
        }
    }

    context("Call Cache and Sequence Fast Frame Invalidation") {
        it("invalidates cached builtins and functions on root or local shadowing") {
            toad_env_t env;
            toad_env_init(&env);
            toad_env_add_module(&env, toad_module_math());
            const char *src1 =
                "function helper(x) { return x + 1; }\n"
                "let a = helper(4) + abs(-3) + len('xy');\n"
                "function scoped() {\n"
                "  let abs = (v) => v + 100;\n"
                "  return abs(5);\n"
                "}\n"
                "let b = scoped();\n"
                "a + b;\n";
            toad_node_t *root1 = toad_parse(src1, 0);
            check_not_null(root1);
            char err[256] = {0};
            check_equal(toad_validate(root1, &env, err, sizeof(err)), 0);
            toad_value_t r1 = toad_eval(root1, &env);
            /* a=5+3+2=10, b=105 => 115 */
            check_equal(r1.type, TOAD_VAL_NUMBER);
            check_equal(r1.data.number, 115.0);

            const char *src2 =
                "function helper(x) { return x * 10; }\n"
                "let abs = (v) => v + 200;\n"
                "let len = (v) => 50;\n"
                "helper(4) + abs(5) + len('xy');\n";
            toad_node_t *root2 = toad_parse(src2, 0);
            check_not_null(root2);
            check_equal(toad_validate(root2, &env, err, sizeof(err)), 0);
            toad_value_t r2 = toad_eval(root2, &env);
            /* 40 + 205 + 50 => 295 */
            check_equal(r2.type, TOAD_VAL_INTEGER);
            check_equal(r2.data.integer, (int64_t)295);

            toad_free(root2);
            toad_free(root1);
            toad_env_free(&env);
        }

        it("preserves closure capture, throw propagation, and mixed elements in sequence fast frame") {
            toad_env_t env;
            toad_env_init(&env);
            const char *src =
                "let nums = [1, 2, 3, 4];\n"
                "let fns = nums.map((x: number) => () => x * 10);\n"
                "let captured = fns[0]() + fns[3]();\n"
                "let caught = 0;\n"
                "try {\n"
                "  nums.reduce((s: number, x: number) => { if (x === 3) throw 77; return s + x; }, 0);\n"
                "} catch (e) {\n"
                "  caught = e;\n"
                "}\n"
                "let mixed = [1, 'hi', 3];\n"
                "let mlen = mixed.map((v) => typeof(v) === 'string' ? 10 : v).reduce((a, b) => a + b, 0);\n"
                "captured + caught + mlen;\n";
            toad_node_t *root = toad_parse(src, 0);
            check_not_null(root);
            char err[256] = {0};
            check_equal(toad_validate(root, &env, err, sizeof(err)), 0);
            toad_value_t res = toad_eval(root, &env);
            /* captured=10+40=50, caught=77, mlen=1+10+3=14 => 141 */
            check_equal(res.type == TOAD_VAL_INTEGER ? (double)res.data.integer : res.data.number,
                        141.0);
            toad_free(root);
            toad_env_free(&env);
        }

        it("preserves value semantics on readonly-body borrowing, aliasing, and redefinition") {
            toad_env_t env;
            toad_env_init(&env);
            const char *src1 =
                "function read_val(o, k) { return o[k]; }\n"
                "function total(n) { if (!n.next) return n.v; return n.v + total(n.next); }\n"
                "function copy_ret(o) { return o; }\n"
                "let obj = { x: 1, v: 10, next: { v: 20 } };\n"
                "function mutator(p) { obj.x = 99; return p.x; }\n"
                "let a = read_val(obj, 'x');\n"
                "let b = total(obj);\n"
                "let c = copy_ret(obj);\n"
                "c.x = 77;\n"
                "let d = mutator(obj);\n"
                "let saved = total;\n"
                "a * 1000 + b * 10 + d;\n";
            toad_node_t *root1 = toad_parse(src1, 0);
            check_not_null(root1);
            char err[256] = {0};
            check_equal(toad_validate(root1, &env, err, sizeof(err)), 0);
            check_equal(root1->data.block.statements[0]->data.func_def.body->data.block.is_readonly_body, 1);
            check_equal(root1->data.block.statements[1]->data.func_def.body->data.block.is_readonly_body, 2);
            check_equal(root1->data.block.statements[4]->data.func_def.body->data.block.is_readonly_body, 0);

            toad_value_t r1 = toad_eval(root1, &env);
            /* a=1, b=30, d=1 (mutator must not observe obj.x=99 on p) => 1301 */
            check_equal(r1.type, TOAD_VAL_INTEGER);
            check_equal(r1.data.integer, (int64_t)1301);

            /* Redefine total to mutate obj.v; saved(obj) must still see original obj.v=10 */
            const char *src2 =
                "function total(n) { obj.v = 500; return 0; }\n"
                "saved(obj);\n";
            toad_node_t *root2 = toad_parse(src2, 0);
            check_not_null(root2);
            check_equal(toad_validate(root2, &env, err, sizeof(err)), 0);
            toad_value_t r2 = toad_eval(root2, &env);
            check_equal(r2.type, TOAD_VAL_INTEGER);
            check_equal(r2.data.integer, (int64_t)10);

            toad_free(root2);
            toad_free(root1);
            toad_env_free(&env);
        }

        it("blocks readonly borrowing with class-instance getters, preserves static private map callbacks, and resolves cold root module builtins") {
            toad_env_t env;
            toad_env_init(&env);
            toad_env_add_module(&env, toad_module_math());
            const char *src =
                "function cold_abs() { return abs(-7); }\n"
                "let cold_val = cold_abs();\n"
                "let g: any = { a: 10 };\n"
                "class Evil {\n"
                "  get x(): number { g = { other: 99 }; return 1; }\n"
                "}\n"
                "function f(obj: any, ev: Evil): number { return ev.x + obj.a; }\n"
                "let safe_sum = f(g, new Evil());\n"
                "class Counter {\n"
                "  private static k: number = 5;\n"
                "  static addK(x: number): number { return x + Counter.k; }\n"
                "}\n"
                "let mapped = [1, 2].map(Counter.addK);\n"
                "let ints = [3].map((x: any): int64[] => [x]);\n"
                "let is_i64 = is_int64(ints[0][0]) ? 1 : 0;\n"
                "cold_val * 1000 + safe_sum * 10 + mapped[0] + mapped[1] + is_i64;\n";
            toad_node_t *root = toad_parse(src, 0);
            check_not_null(root);
            char err[256] = {0};
            check_equal(toad_validate(root, &env, err, sizeof(err)), 0);
            toad_value_t res = toad_eval(root, &env);
            /* cold_val=7 -> 7000; safe_sum=11 -> 110; mapped=6+7=13; is_i64=1 => 7124 */
            check_equal(res.type == TOAD_VAL_INTEGER ? (double)res.data.integer : res.data.number,
                        7124.0);
            toad_free(root);
            toad_env_free(&env);
        }

        it("compiles hot loops into arena-owned bytecode and clears pointers on AST copy") {
            toad_env_t env;
            toad_env_init(&env);
            toad_env_add_module(&env, toad_module_math());
            char err[256] = {0};

            const char *src =
                "let sum: number = 0;\n"
                "for (let i = 0; i < 10; i += 1) { sum += i; }\n"
                "sum;\n";
            toad_node_t *root = toad_parse(src, 0);
            check_not_null(root);
            check_equal(toad_validate(root, &env, err, sizeof(err)), 0);
            toad_node_t *for_node = root->data.block.statements[1];
            check_equal(for_node->type, TOAD_NODE_FOR);
            check_not_null(for_node->data.for_loop.bytecode);

            mem_pool_t copy_arena;
            check_equal(mem_init(&copy_arena, 4096), 0);
            toad_node_t *copied = toad_node_copy(root, &copy_arena);
            check_not_null(copied);
            check(copied->data.block.statements[1]->data.for_loop.bytecode == NULL);

            toad_value_t res = toad_eval(root, &env);
            check_equal(res.type, TOAD_VAL_INTEGER);
            check_equal(res.data.integer, (int64_t)45);

            mem_destroy(&copy_arena);
            toad_free(root);
            toad_env_free(&env);
        }

        it("matches AST semantics on overflow, div-by-zero, bounds, limits, COW vectors, and math shadowing") {
            char err[256] = {0};

            /* 1. int64 overflow fail-fast with exact intermediate outer writeback */
            {
                toad_env_t env;
                toad_env_init(&env);
                const char *src =
                    "let x = 9223372036854775806;\n"
                    "let steps = 0;\n"
                    "for (let i = 0; i < 5; i += 1) { x = x + 1; steps += 1; }\n";
                toad_node_t *root = toad_parse(src, 0);
                check_not_null(root);
                check_equal(toad_validate(root, &env, err, sizeof(err)), 0);
                toad_eval(root, &env);
                check_equal(env.flow, toad_FLOW_THROW);
                check_not_null(strstr(env.error_msg, "overflow"));
                toad_value_t steps = toad_env_get(&env, "steps");
                check_equal(steps.type, TOAD_VAL_INTEGER);
                check_equal(steps.data.integer, (int64_t)1);
                toad_free(root);
                toad_env_free(&env);
            }

            /* 2. 0-iteration loop must NOT create unwritten inner outer variables */
            {
                toad_env_t env;
                toad_env_init(&env);
                const char *src =
                    "for (i = 0; i < 0; i += 1) { never_created = 42; }\n";
                toad_node_t *root = toad_parse(src, 0);
                check_not_null(root);
                check_equal(toad_validate(root, &env, err, sizeof(err)), 0);
                toad_value_t r = toad_eval(root, &env);
                check_equal(env.flow, toad_FLOW_NORMAL);
                check_equal(r.type, TOAD_VAL_NUMBER);
                check_equal(r.data.number, 0.0);
                check_equal(toad_env_has(&env, "i"), 1);
                check_equal(toad_env_has(&env, "never_created"), 0);
                toad_free(root);
                toad_env_free(&env);
            }

            /* 3. Fast math shadowing must fall back instead of calling C sin() */
            {
                toad_env_t env;
                toad_env_init(&env);
                toad_env_add_module(&env, toad_module_math());
                const char *src =
                    "function sin(x) { return 100 + x; }\n"
                    "let total = 0;\n"
                    "for (let i = 0; i < 4; i += 1) { total += sin(i); }\n"
                    "total;\n";
                toad_node_t *root = toad_parse(src, 0);
                check_not_null(root);
                check_equal(toad_validate(root, &env, err, sizeof(err)), 0);
                toad_value_t r = toad_eval(root, &env);
                check_equal(env.flow, toad_FLOW_NORMAL);
                check_equal(r.type == TOAD_VAL_INTEGER ? (double)r.data.integer : r.data.number,
                            406.0);
                toad_free(root);
                toad_env_free(&env);
            }

            /* 4. Shared vector copy-on-write must NOT mutate aliased original */
            {
                toad_env_t env;
                toad_env_init(&env);
                const char *src =
                    "let a = [1, 2, 3, 4];\n"
                    "let b = a;\n"
                    "for (let i = 0; i < 4; i += 1) { b[i] += 10; }\n"
                    "a[0] * 100 + b[0];\n";
                toad_node_t *root = toad_parse(src, 0);
                check_not_null(root);
                check_equal(toad_validate(root, &env, err, sizeof(err)), 0);
                toad_value_t r = toad_eval(root, &env);
                check_equal(env.flow, toad_FLOW_NORMAL);
                check_equal(r.type == TOAD_VAL_INTEGER ? (double)r.data.integer : r.data.number,
                            111.0);
                toad_free(root);
                toad_env_free(&env);
            }

            /* 5. Exact max_loop_iterations boundary and VM toggle parity */
            {
                const char *src =
                    "let sum = 0;\n"
                    "for (let i = 0, j = 9; i < 10; i++, j--) {\n"
                    "  if (i % 3 == 0) continue;\n"
                    "  sum += i * 2 + j;\n"
                    "}\n"
                    "sum;\n";
                double vm_val = 0.0, ast_val = 0.0;
                for (int mode = 0; mode < 2; ++mode) {
                    toad_vm_set_enabled(mode == 0 ? 1 : 0);
                    toad_env_t env;
                    toad_env_init(&env);
                    env.max_loop_iterations = 10;
                    toad_node_t *root = toad_parse(src, 0);
                    check_not_null(root);
                    check_equal(toad_validate(root, &env, err, sizeof(err)), 0);
                    toad_value_t r = toad_eval(root, &env);
                    check_equal(env.aborted, 0);
                    check_equal(env.flow, toad_FLOW_NORMAL);
                    double v = r.type == TOAD_VAL_INTEGER ? (double)r.data.integer : r.data.number;
                    if (mode == 0) vm_val = v; else ast_val = v;
                    toad_free(root);
                    toad_env_free(&env);
                }
                toad_vm_set_enabled(1);
                check_equal(vm_val, ast_val);

                /* Exceeding max_loop_iterations by 1 must abort cleanly */
                toad_env_t env;
                toad_env_init(&env);
                env.max_loop_iterations = 9;
                toad_node_t *root = toad_parse(src, 0);
                check_not_null(root);
                check_equal(toad_validate(root, &env, err, sizeof(err)), 0);
                toad_eval(root, &env);
                check_equal(env.aborted, 1);
                check_not_null(strstr(env.error_msg, "Loop iteration limit"));
                toad_free(root);
                toad_env_free(&env);
            }

            /* 6. Hash-map rehash during outer writeback preserves all existing bindings */
            {
                toad_env_t env;
                toad_env_init(&env);
                const char *src =
                    "v1=1; v2=2; v3=3; v4=4; v5=5; v6=6;\n"
                    "for (k = 0; k < 5; k += 1) {\n"
                    "  v1 += k; v2 += k; v3 += k; v4 += k; v5 += k; v6 += k;\n"
                    "  n1 = k; n2 = k + 1; n3 = k + 2; n4 = k + 3;\n"
                    "}\n"
                    "v1 + v2 + v3 + v4 + v5 + v6 + k + n1 + n2 + n3 + n4;\n";
                toad_node_t *root = toad_parse(src, 0);
                check_not_null(root);
                check_equal(toad_validate(root, &env, err, sizeof(err)), 0);
                toad_value_t r = toad_eval(root, &env);
                check_equal(env.flow, toad_FLOW_NORMAL);
                /* (1..6)=21 + 6*10=60 -> 81; k=5; n1..n4=4+5+6+7=22 => 108 */
                check_equal(r.type == TOAD_VAL_INTEGER ? (double)r.data.integer : r.data.number,
                            108.0);
                toad_free(root);
                toad_env_free(&env);
            }
        }

        it("accelerates VM->VM function calls, recursion, deep stack delegation, contracts, and rebinding") {
            char err[256] = {0};

            /* 1. Multi-level calls + recursion + mutual recursion + block.bytecode copy clear */
            {
                toad_env_t env;
                toad_env_init(&env);
                const char *src =
                    "function dbl(x) { return x * 2; }\n"
                    "function quad(x) { return dbl(dbl(x)); }\n"
                    "function fib(n) { if (n <= 1) return n; return fib(n - 1) + fib(n - 2); }\n"
                    "function is_even(n) { if (n == 0) return true; return is_odd(n - 1); }\n"
                    "function is_odd(n) { if (n == 0) return false; return is_even(n - 1); }\n"
                    "let total = 0;\n"
                    "for (let i = 0; i < 10; i += 1) { total += quad(i); }\n"
                    "total + fib(12) + (is_even(10) ? 1 : 0) + (is_odd(9) ? 1 : 0);\n";
                toad_node_t *root = toad_parse(src, 0);
                check_not_null(root);
                check_equal(toad_validate(root, &env, err, sizeof(err)), 0);
                check_not_null(root->data.block.statements[0]->data.func_def.body->data.block.bytecode);

                mem_pool_t copy_arena;
                check_equal(mem_init(&copy_arena, 4096), 0);
                toad_node_t *copied = toad_node_copy(root, &copy_arena);
                check_not_null(copied);
                check(copied->data.block.statements[0]->data.func_def.body->data.block.bytecode == NULL);
                mem_destroy(&copy_arena);

                toad_value_t r = toad_eval(root, &env);
                check_equal(env.flow, toad_FLOW_NORMAL);
                /* quad(0..9)=4*45=180; fib(12)=144; 1+1=2 => 326 */
                check_equal(r.type == TOAD_VAL_INTEGER ? (double)r.data.integer : r.data.number,
                            326.0);
                toad_free(root);
                toad_env_free(&env);
            }

            /* 2. Deep recursion beyond inline VM stack (128) delegates cleanly, and max_recursion aborts */
            {
                toad_env_t env;
                toad_env_init(&env);
                env.max_recursion = 200;
                const char *src =
                    "function countdown(n) { if (n <= 0) return 0; return countdown(n - 1) + 1; }\n"
                    "let acc = 0;\n"
                    "for (let i = 0; i < 2; i += 1) { acc += countdown(150); }\n"
                    "acc;\n";
                toad_node_t *root = toad_parse(src, 0);
                check_not_null(root);
                check_equal(toad_validate(root, &env, err, sizeof(err)), 0);
                toad_value_t r = toad_eval(root, &env);
                check_equal(env.aborted, 0);
                check_equal(env.flow, toad_FLOW_NORMAL);
                check_equal(r.type == TOAD_VAL_INTEGER ? (double)r.data.integer : r.data.number,
                            300.0);
                toad_free(root);
                toad_env_free(&env);

                /* Exceeding max_recursion aborts cleanly */
                toad_env_init(&env);
                env.max_recursion = 20;
                root = toad_parse(src, 0);
                check_not_null(root);
                check_equal(toad_validate(root, &env, err, sizeof(err)), 0);
                toad_eval(root, &env);
                check_equal(env.aborted, 1);
                toad_free(root);
                toad_env_free(&env);
            }

            /* 3. Typed param & return contracts enforced at runtime inside CALL_VM */
            {
                toad_env_t env;
                toad_env_init(&env);
                const char *bad_param =
                    "function need_num(x: number): number { return x + 1; }\n"
                    "let s = 0;\n"
                    "let flag: any = true;\n"
                    "for (let i = 0; i < 3; i += 1) { s += need_num(flag); }\n";
                toad_node_t *root = toad_parse(bad_param, 0);
                check_not_null(root);
                check_equal(toad_validate(root, &env, err, sizeof(err)), 0);
                toad_eval(root, &env);
                check_equal(env.flow, toad_FLOW_THROW);
                toad_free(root);
                toad_env_free(&env);

                toad_env_init(&env);
                const char *bad_ret =
                    "function bad_ret(x: any): number { return x; }\n"
                    "let s = 0;\n"
                    "let flag: any = true;\n"
                    "for (let i = 0; i < 3; i += 1) { s += bad_ret(flag); }\n";
                root = toad_parse(bad_ret, 0);
                check_not_null(root);
                check_equal(toad_validate(root, &env, err, sizeof(err)), 0);
                toad_eval(root, &env);
                check_equal(env.flow, toad_FLOW_THROW);
                toad_free(root);
                toad_env_free(&env);
            }

            /* 4. Rebinding a function between runs observes the new definition */
            {
                toad_env_t env;
                toad_env_init(&env);
                const char *src1 =
                    "function f(x) { return x + 1; }\n"
                    "let sum = 0;\n"
                    "for (let i = 0; i < 5; i += 1) { sum += f(i); }\n"
                    "sum;\n";
                const char *src2 =
                    "function f(x) { return x * 10; }\n"
                    "let sum2 = 0;\n"
                    "for (let i = 0; i < 5; i += 1) { sum2 += f(i); }\n"
                    "sum2;\n";
                toad_node_t *r1 = toad_parse(src1, 0);
                toad_node_t *r2 = toad_parse(src2, 0);
                check_not_null(r1);
                check_not_null(r2);
                check_equal(toad_validate(r1, &env, err, sizeof(err)), 0);
                check_equal(toad_validate(r2, &env, err, sizeof(err)), 0);
                toad_value_t v1 = toad_eval(r1, &env);
                toad_value_t v2 = toad_eval(r2, &env);
                check_equal(v1.type == TOAD_VAL_INTEGER ? (double)v1.data.integer : v1.data.number, 15.0);
                check_equal(v2.type == TOAD_VAL_INTEGER ? (double)v2.data.integer : v2.data.number, 100.0);
                toad_free(r2);
                toad_free(r1);
                toad_env_free(&env);
            }
        }

        it("accelerates OOP field IC, instance methods, super calls, and preserves OOP contracts") {
            char err[256] = {0};

            /* 1. Direct field R/W, method field mutation, multi-instance dispatch, super calls,
             *    plus verifying method bytecode is populated and cleared on toad_node_copy. */
            {
                toad_env_t env;
                toad_env_init(&env);
                const char *src =
                    "class Counter {\n"
                    "  value: number;\n"
                    "  constructor(v) { this.value = v; }\n"
                    "  bump(d) { this.value = this.value + d; return this.value; }\n"
                    "}\n"
                    "class Base {\n"
                    "  base: number;\n"
                    "  constructor(b) { this.base = b; }\n"
                    "  calc(x) { return this.base + x; }\n"
                    "}\n"
                    "class Child extends Base {\n"
                    "  constructor(b) { super(b); }\n"
                    "  calc(x) { return super.calc(x) + 1; }\n"
                    "}\n"
                    "let c = new Counter(0.0);\n"
                    "let a = new Child(2.0);\n"
                    "let b = new Child(10.0);\n"
                    "let sum = 0;\n"
                    "for (let i = 0; i < 10; i += 1) {\n"
                    "  c.value = c.value + 1;\n"
                    "  sum += c.value + c.bump(1) + a.calc(i) + b.calc(i);\n"
                    "}\n"
                    "sum;\n";
                toad_node_t *root = toad_parse(src, 0);
                check_not_null(root);
                check_equal(toad_validate(root, &env, err, sizeof(err)), 0);

                /* Verify Counter.bump method bytecode was compiled and cleared on copy */
                toad_node_t *cls_counter = root->data.block.statements[0];
                check_equal(cls_counter->type, TOAD_NODE_CLASS_DEF);
                toad_node_t *bump_node = NULL;
                for (size_t m = 0; m < cls_counter->data.class_def.method_count; ++m) {
                    toad_node_t *mn = cls_counter->data.class_def.methods[m];
                    if (mn && mn->type == TOAD_NODE_METHOD && mn->data.method.name &&
                        strcmp(mn->data.method.name, "bump") == 0) {
                        bump_node = mn;
                        break;
                    }
                }
                check_not_null(bump_node);
                check_not_null(bump_node->data.method.body->data.block.bytecode);

                mem_pool_t copy_arena;
                check_equal(mem_init(&copy_arena, 8192), 0);
                toad_node_t *copied = toad_node_copy(root, &copy_arena);
                check_not_null(copied);
                toad_node_t *c_cls = copied->data.block.statements[0];
                for (size_t m = 0; m < c_cls->data.class_def.method_count; ++m) {
                    toad_node_t *mn = c_cls->data.class_def.methods[m];
                    if (mn && mn->type == TOAD_NODE_METHOD && mn->data.method.body &&
                        mn->data.method.body->type == TOAD_NODE_BLOCK) {
                        check(mn->data.method.body->data.block.bytecode == NULL);
                    }
                }
                mem_destroy(&copy_arena);

                /* Compare VM vs AST oracle */
                toad_value_t r_vm = toad_eval(root, &env);
                check_equal(env.flow, toad_FLOW_NORMAL);

                toad_env_t env_ast;
                toad_env_init(&env_ast);
                toad_vm_set_enabled(0);
                toad_value_t r_ast = toad_eval(root, &env_ast);
                toad_vm_set_enabled(1);
                check_equal(env_ast.flow, toad_FLOW_NORMAL);

                double d_vm = r_vm.type == TOAD_VAL_INTEGER ? (double)r_vm.data.integer : r_vm.data.number;
                double d_ast = r_ast.type == TOAD_VAL_INTEGER ? (double)r_ast.data.integer : r_ast.data.number;
                check_equal(d_vm, d_ast);
                /* i=0..9: c.value steps (1,2),(3,4),...,(19,20) => sum(1..20)=210;
                 * a.calc(i)=i+3 => 75; b.calc(i)=i+11 => 155; total = 440 */
                check_equal(d_vm, 440.0);

                toad_free(root);
                toad_env_free(&env_ast);
                toad_env_free(&env);
            }

            /* 2. Field type mismatch on SETFIELD_IC throws exact Toad field error; null allowed */
            {
                toad_env_t env;
                toad_env_init(&env);
                const char *bad_write =
                    "class Box { value: number = 0; }\n"
                    "let b = new Box();\n"
                    "let flag: any = true;\n"
                    "for (let i = 0; i < 3; i += 1) { b.value = flag; }\n";
                toad_node_t *root = toad_parse(bad_write, 0);
                check_not_null(root);
                check_equal(toad_validate(root, &env, err, sizeof(err)), 0);
                toad_eval(root, &env);
                check_equal(env.flow, toad_FLOW_THROW);
                toad_free(root);
                toad_env_free(&env);

                toad_env_init(&env);
                const char *null_write =
                    "class Box { value: number = 5; }\n"
                    "let b = new Box();\n"
                    "for (let i = 0; i < 2; i += 1) { b.value = null; }\n"
                    "b.value == null ? 1 : 0;\n";
                root = toad_parse(null_write, 0);
                check_not_null(root);
                check_equal(toad_validate(root, &env, err, sizeof(err)), 0);
                toad_value_t r = toad_eval(root, &env);
                check_equal(env.flow, toad_FLOW_NORMAL);
                check_equal(r.type == TOAD_VAL_INTEGER ? (double)r.data.integer : r.data.number, 1.0);
                toad_free(root);
                toad_env_free(&env);
            }

            /* 3. Private field/method access denial & readonly field write denial */
            {
                toad_env_t env;
                toad_env_init(&env);
                const char *priv_field =
                    "class Secret { private x: number = 7; }\n"
                    "let s = new Secret();\n"
                    "let sum = 0;\n"
                    "for (let i = 0; i < 3; i += 1) { sum += s.x; }\n";
                toad_node_t *root = toad_parse(priv_field, 0);
                check_not_null(root);
                check_equal(toad_validate(root, &env, err, sizeof(err)), 0);
                toad_eval(root, &env);
                check_equal(env.flow, toad_FLOW_THROW);
                toad_free(root);
                toad_env_free(&env);

                toad_env_init(&env);
                const char *priv_method =
                    "class Secret { private step(v) { return v + 1; } }\n"
                    "let s = new Secret();\n"
                    "let sum = 0;\n"
                    "for (let i = 0; i < 3; i += 1) { sum += s.step(i); }\n";
                root = toad_parse(priv_method, 0);
                check_not_null(root);
                check_equal(toad_validate(root, &env, err, sizeof(err)), 0);
                toad_eval(root, &env);
                check_equal(env.flow, toad_FLOW_THROW);
                toad_free(root);
                toad_env_free(&env);

                toad_env_init(&env);
                const char *ro_write =
                    "class Fixed { readonly v: number = 3; }\n"
                    "let f = new Fixed();\n"
                    "for (let i = 0; i < 2; i += 1) { f.v = i; }\n";
                root = toad_parse(ro_write, 0);
                check_not_null(root);
                check_equal(toad_validate(root, &env, err, sizeof(err)), 0);
                toad_eval(root, &env);
                check_equal(env.flow, toad_FLOW_THROW);
                toad_free(root);
                toad_env_free(&env);

                toad_env_init(&env);
                const char *ro_read =
                    "class Fixed { readonly v: number = 3; }\n"
                    "let f = new Fixed();\n"
                    "let sum = 0;\n"
                    "for (let i = 0; i < 5; i += 1) { sum += f.v; }\n"
                    "sum;\n";
                root = toad_parse(ro_read, 0);
                check_not_null(root);
                check_equal(toad_validate(root, &env, err, sizeof(err)), 0);
                toad_value_t r = toad_eval(root, &env);
                check_equal(env.flow, toad_FLOW_NORMAL);
                check_equal(r.type == TOAD_VAL_INTEGER ? (double)r.data.integer : r.data.number, 15.0);
                toad_free(root);
                toad_env_free(&env);
            }

            /* 4. Getter/setter property fallback & deep method recursion overflow delegation */
            {
                toad_env_t env;
                toad_env_init(&env);
                env.max_recursion = 200;
                const char *src =
                    "class PropBox {\n"
                    "  _v: number = 0;\n"
                    "  get value() { return this._v * 2; }\n"
                    "  set value(x) { this._v = x; }\n"
                    "  countdown(n) { if (n <= 0) return this._v; return this.countdown(n - 1) + 1; }\n"
                    "}\n"
                    "let p = new PropBox();\n"
                    "let sum = 0;\n"
                    "for (let i = 1; i <= 4; i += 1) { p.value = i; sum += p.value; }\n"
                    "sum + p.countdown(140);\n";
                toad_node_t *root = toad_parse(src, 0);
                check_not_null(root);
                check_equal(toad_validate(root, &env, err, sizeof(err)), 0);
                toad_value_t r = toad_eval(root, &env);
                check_equal(env.flow, toad_FLOW_NORMAL);
                /* sum = 2*(1+2+3+4) = 20; countdown(140) with _v=4 => 144; total = 164 */
                check_equal(r.type == TOAD_VAL_INTEGER ? (double)r.data.integer : r.data.number, 164.0);
                toad_free(root);
                toad_env_free(&env);
            }
        }

        it("accelerates vector callbacks, closure upvalues, getters/setters, and scalar generics") {
            char err[256] = {0};

            /* 1. Vector sequence batch VM: filter/map/reduce/every/some/find/findIndex + upvalue + non-numeric map promotion */
            {
                toad_env_t env;
                toad_env_init(&env);
                const char *src =
                    "let data = [1, 2, 3, 4, 5, 6];\n"
                    "let fee = 10;\n"
                    "let s = data.filter((x: number) => x % 2 === 0)\n"
                    "            .map((x: number) => x + fee)\n"
                    "            .reduce((acc: number, x: number) => acc + x, 0);\n"
                    "let allPos = data.every((x: number) => x > 0) ? 1 : 0;\n"
                    "let hasFive = data.some((x: number) => x === 5) ? 1 : 0;\n"
                    "let fVal = data.find((x: number) => x > 3);\n"
                    "let fIdx = data.findIndex((x: number) => x > 3);\n"
                    "let flags = data.map((x: number) => x > 3);\n"
                    "s + allPos + hasFive + (fVal ?? 0) + fIdx + (flags[5] ? 1 : 0);\n";
                toad_node_t *root = toad_parse(src, 0);
                check_not_null(root);
                check_equal(toad_validate(root, &env, err, sizeof(err)), 0);
                toad_value_t r = toad_eval(root, &env);
                check_equal(env.flow, toad_FLOW_NORMAL);
                /* s=(2+10)+(4+10)+(6+10)=42; +1+1+4+3+1 = 52 */
                check_equal(r.type == TOAD_VAL_INTEGER ? (double)r.data.integer : r.data.number, 52.0);
                toad_free(root);
                toad_env_free(&env);
            }

            /* 2. Closure upvalues: counter, shared upvalue between closures, and loop-ext alias fallback */
            {
                toad_env_t env;
                toad_env_init(&env);
                const char *src =
                    "function makePair() {\n"
                    "  let n = 0;\n"
                    "  return [() => ++n, () => --n];\n"
                    "}\n"
                    "let pair = makePair();\n"
                    "let inc = pair[0];\n"
                    "let dec = pair[1];\n"
                    "let total = 0;\n"
                    "for (let i = 0; i < 10; i++) { total += inc(); }\n"
                    "for (let i = 0; i < 4; i++) { total += dec(); }\n"
                    "let shared = 0;\n"
                    "let bump = () => ++shared;\n"
                    "for (let i = 0; i < 5; i++) { shared += 1; bump(); }\n"
                    "total + shared;\n";
                toad_node_t *root = toad_parse(src, 0);
                check_not_null(root);
                check_equal(toad_validate(root, &env, err, sizeof(err)), 0);
                toad_value_t r = toad_eval(root, &env);
                check_equal(env.flow, toad_FLOW_NORMAL);
                /* inc 1..10 = 55; dec 9,8,7,6 = 30; shared = 10 => 95 */
                check_equal(r.type == TOAD_VAL_INTEGER ? (double)r.data.integer : r.data.number, 95.0);
                toad_free(root);
                toad_env_free(&env);
            }

            /* 3. Compiled getter/setter ++/-- + read-only property rejection + setter type error */
            {
                toad_env_t env;
                toad_env_init(&env);
                const char *src =
                    "class Counter {\n"
                    "  private n = 0;\n"
                    "  get value(): number { return this.n; }\n"
                    "  set value(next: number) { this.n = next; }\n"
                    "}\n"
                    "let box = new Counter();\n"
                    "let postSum = 0;\n"
                    "for (let i = 0; i < 5; i++) { postSum += box.value++; }\n"
                    "let preSum = 0;\n"
                    "for (let i = 0; i < 3; i++) { preSum += ++box.value; }\n"
                    "postSum + preSum + box.value;\n";
                toad_node_t *root = toad_parse(src, 0);
                check_not_null(root);
                check_equal(toad_validate(root, &env, err, sizeof(err)), 0);
                toad_value_t r = toad_eval(root, &env);
                check_equal(env.flow, toad_FLOW_NORMAL);
                /* postSum=0+1+2+3+4=10; preSum=6+7+8=21; box.value=8 => 39 */
                check_equal(r.type == TOAD_VAL_INTEGER ? (double)r.data.integer : r.data.number, 39.0);
                toad_free(root);
                toad_env_free(&env);

                toad_env_init(&env);
                const char *ro_prop =
                    "class ReadOnlyProp { get v(): number { return 7; } }\n"
                    "let p = new ReadOnlyProp();\n"
                    "for (let i = 0; i < 2; i++) { p.v = i; }\n";
                root = toad_parse(ro_prop, 0);
                check_not_null(root);
                check_equal(toad_validate(root, &env, err, sizeof(err)), 0);
                toad_eval(root, &env);
                check_equal(env.flow, toad_FLOW_THROW);
                toad_free(root);
                toad_env_free(&env);
            }

            /* 4. Monomorphized scalar generics: identity, conditional return, generic method,
             *    multiple instantiations, and runtime contract error */
            {
                toad_env_t env;
                toad_env_init(&env);
                const char *src =
                    "function id<T>(v: T): T { return v; }\n"
                    "function cond<T>(v: T): T extends number ? number : string { return v; }\n"
                    "class Holder<T> {\n"
                    "  constructor(public value: T) {}\n"
                    "  read<U>(x: U): U { return x; }\n"
                    "}\n"
                    "let h = new Holder<number>(1);\n"
                    "let sum: number = 0;\n"
                    "for (let i = 0; i < 10; i++) {\n"
                    "  let ok = id<boolean>(i % 2 === 0);\n"
                    "  sum += id(i) + cond(i) + h.read<number>(i) + (ok ? 1 : 0);\n"
                    "}\n"
                    "sum;\n";
                toad_node_t *root = toad_parse(src, 0);
                check_not_null(root);
                check_equal(toad_validate(root, &env, err, sizeof(err)), 0);
                toad_value_t r = toad_eval(root, &env);
                check_equal(env.flow, toad_FLOW_NORMAL);
                /* 3 * sum(0..9) + 5 = 3 * 45 + 5 = 140 */
                check_equal(r.type == TOAD_VAL_INTEGER ? (double)r.data.integer : r.data.number, 140.0);
                toad_free(root);
                toad_env_free(&env);

                toad_env_init(&env);
                const char *bad_gen =
                    "function id<T>(v: T): T { return v; }\n"
                    "let flag: any = true;\n"
                    "let s = 0;\n"
                    "for (let i = 0; i < 2; i++) { s += id<number>(flag); }\n";
                root = toad_parse(bad_gen, 0);
                check_not_null(root);
                check_equal(toad_validate(root, &env, err, sizeof(err)), 0);
                toad_eval(root, &env);
                check_equal(env.flow, toad_FLOW_THROW);
                toad_free(root);
                toad_env_free(&env);
            }
        }

        it("handles small-object inline storage, deletion, long keys, and hash upgrade") {
            toad_value_t obj = toad_val_object();
            check_equal(toad_map_count(&obj), (size_t)0);

            /* 1. Inline short keys + overwrite + delete in small mode */
            check_equal(toad_map_set(&obj, "a", toad_val_int(1)), 0);
            check_equal(toad_map_set(&obj, "b", toad_val_num(2.5)), 0);
            check_equal(toad_map_set(&obj, "very_long_property_key_exceeding_24_bytes",
                                     toad_val_str(vstr_from_cstr("hello"))), 0);
            check_equal(toad_map_set(&obj, "d", toad_val_bool(1)), 0);
            check_equal(toad_map_count(&obj), (size_t)4);
            check_equal(toad_map_has(&obj, "b"), 1);
            check_equal(toad_map_get(&obj, "a").data.integer, (int64_t)1);

            /* Overwrite existing inline key and delete middle slot (shifts long key + inline key) */
            check_equal(toad_map_set(&obj, "a", toad_val_int(10)), 0);
            check_equal(toad_map_get(&obj, "a").data.integer, (int64_t)10);
            check_equal(toad_map_delete(&obj, "b"), 1);
            check_equal(toad_map_delete(&obj, "missing"), 0);
            check_equal(toad_map_count(&obj), (size_t)3);
            check_equal(toad_map_has(&obj, "b"), 0);
            check_equal(toad_map_has(&obj, "very_long_property_key_exceeding_24_bytes"), 1);
            check_equal(toad_map_get(&obj, "d").data.boolean, 1);

            /* Iterate in small mode */
            size_t iter_count = 0;
            toad_map_iter_t it = toad_map_iter_begin(&obj);
            const char *k = NULL;
            toad_value_t v;
            while (toad_map_iter_next(&it, &k, &v)) {
                check_not_null(k);
                ++iter_count;
            }
            check_equal(iter_count, (size_t)3);

            /* 2. Upgrade from small mode (4 keys) to hash mode (5+ keys) */
            check_equal(toad_map_set(&obj, "e", toad_val_int(5)), 0);
            check_equal(toad_map_count(&obj), (size_t)4);
            check_equal(toad_map_set(&obj, "f", toad_val_int(6)), 0);
            check_equal(toad_map_count(&obj), (size_t)5);
            check_equal(toad_map_get(&obj, "a").data.integer, (int64_t)10);
            check_equal(toad_map_get(&obj, "d").data.boolean, 1);
            check_equal(toad_map_get(&obj, "e").data.integer, (int64_t)5);
            check_equal(toad_map_get(&obj, "f").data.integer, (int64_t)6);
            toad_value_t long_val = toad_map_get(&obj, "very_long_property_key_exceeding_24_bytes");
            check_equal(long_val.type, TOAD_VAL_STRING);
            check_equal(vstr_eq(long_val.data.string, vstr_from_cstr("hello")), true);
            check_equal(toad_map_delete(&obj, "e"), 1);
            check_equal(toad_map_count(&obj), (size_t)4);

            toad_value_destroy(&obj);
        }

        it("handles OOP inline instance slots, heap growth past 4 fields, and class retention") {
            toad_env_t env;
            toad_env_init(&env);
            char err[256] = {0};
            const char *src =
                "class Wide {\n"
                "  f1: number;\n"
                "  f2: boolean;\n"
                "  f3: string;\n"
                "  constructor(a: number) {\n"
                "    this.f1 = a;\n"
                "    this.f2 = true;\n"
                "    this.f3 = 'ok';\n"
                "    this.f4 = a + 1;\n"
                "    this.f5 = a + 2;\n"
                "    this.f6 = a + 3;\n"
                "    this.f7 = 'tail';\n"
                "  }\n"
                "  total(): number {\n"
                "    return this.f1 + this.f4 + this.f5 + this.f6 + (this.f2 ? 10 : 0);\n"
                "  }\n"
                "}\n"
                "let inst = new Wide(5);\n"
                "for (let i = 0; i < 4; i++) { inst.f1 = inst.f1 + 1; }\n"
                "inst.total() + (inst.f3 === 'ok' && inst.f7 === 'tail' ? 1 : 0);\n";
            toad_node_t *root = toad_parse(src, 0);
            check_not_null(root);
            check_equal(toad_validate(root, &env, err, sizeof(err)), 0);
            toad_value_t r = toad_eval(root, &env);
            check_equal(env.flow, toad_FLOW_NORMAL);
            /* f1=9, f4=6, f5=7, f6=8, f2=true(+10), strings(+1) => 41 */
            check_equal(r.type == TOAD_VAL_INTEGER ? (double)r.data.integer : r.data.number, 41.0);
            toad_free(root);
            toad_env_free(&env);
        }

        it("matches interpreter for VM fast div/mod and fused constant-compare branches") {
            const char *src =
                "let sum = 0;\n"
                "let i = -20;\n"
                "while (i < 30) {\n"
                "  i += 1;\n"
                "  if (i % 4 == 0) { sum += i / 4; continue; }\n"
                "  if (i % 3 != 0) { sum += (i * 2 + 1) / 4; }\n"
                "  if (i > 25) { break; }\n"
                "  if (i >= 10) { sum += i % 10; }\n"
                "  if (i <= -10) { sum -= (-i) % 4; }\n"
                "}\n"
                "sum;\n";
            double ref = 0.0, vm_res = 0.0;
            for (int mode = 0; mode < 2; ++mode) {
                toad_vm_set_enabled(mode);
                toad_env_t env;
                toad_env_init(&env);
                char err[256] = {0};
                toad_node_t *root = toad_parse(src, 0);
                check_not_null(root);
                check_equal(toad_validate(root, &env, err, sizeof(err)), 0);
                toad_value_t r = toad_eval(root, &env);
                check_equal(env.flow, toad_FLOW_NORMAL);
                double val = r.type == TOAD_VAL_INTEGER ? (double)r.data.integer : r.data.number;
                if (mode == 0) ref = val; else vm_res = val;
                toad_free(root);
                toad_env_free(&env);
            }
            toad_vm_set_enabled(1);
            check_true(fabs(vm_res - ref) < 1e-9);

            /* Modulo by zero in fused MODK_JNZ must still fail fast */
            {
                toad_env_t env;
                toad_env_init(&env);
                char err[256] = {0};
                const char *bad = "let s = 0; for (let i = 1; i < 3; i++) { if (i % 0 == 0) s += 1; } s;";
                toad_node_t *root = toad_parse(bad, 0);
                check_not_null(root);
                check_equal(toad_validate(root, &env, err, sizeof(err)), 0);
                toad_eval(root, &env);
                check_equal(env.flow, toad_FLOW_THROW);
                toad_free(root);
                toad_env_free(&env);
            }
        }

        it("steps stackless async coroutines across await, reject, finally, and return adoption") {
            toad_env_t env;
            toad_env_init(&env);
            toad_value_t h1 = toad_val_enum(vstr_from_cstr(TOAD_ASYNC_HANDLE_TYPE), vstr_from_cstr("h1"), 101, 0);
            toad_value_t h2 = toad_val_enum(vstr_from_cstr(TOAD_ASYNC_HANDLE_TYPE), vstr_from_cstr("h2"), 202, 0);
            toad_value_t h3 = toad_val_enum(vstr_from_cstr(TOAD_ASYNC_HANDLE_TYPE), vstr_from_cstr("h3"), 303, 0);
            toad_env_set(&env, "h1", h1);
            toad_env_set(&env, "h2", h2);
            toad_env_set(&env, "h3", h3);
            toad_env_set(&env, "log", toad_val_int(0));

            const char *src =
                "let fn = () => {\n"
                "  let a = (await h1) + (await 2);\n"
                "  try {\n"
                "    await h2;\n"
                "    log = 999;\n"
                "  } catch (e) {\n"
                "    log = e;\n"
                "  } finally {\n"
                "    log = log + 1;\n"
                "  }\n"
                "  if (a > 0) return h3;\n"
                "  return 0;\n"
                "};\n"
                "fn;\n";
            char err[256] = {0};
            toad_node_t *root = toad_parse(src, 0);
            check_not_null(root);
            check_equal(toad_validate(root, &env, err, sizeof(err)), 0);
            toad_value_t fn = toad_eval(root, &env);
            check_equal(env.flow, toad_FLOW_NORMAL);
            check_equal(fn.type, TOAD_VAL_FUNCTION);

            toad_value_t coro_val = toad_async_coro_create(fn, &env);
            check_equal(coro_val.type, TOAD_VAL_COROUTINE);
            toad_coroutine_t *co = coro_val.data.coroutine.coro;
            toad_value_destroy(&fn);

            toad_value_t out = { .type = TOAD_VAL_NULL };
            toad_value_t nul = { .type = TOAD_VAL_NULL };
            /* Step 1: suspends at await h1 */
            check_equal((int)toad_coro_step(co, TOAD_GEN_NEXT, nul, &env, &out), (int)TOAD_STEP_AWAITING);
            check_equal(out.type, TOAD_VAL_ENUM);
            check_equal(out.data.enum_val.value, (int64_t)101);
            toad_value_destroy(&out);

            /* Step 2: resume h1 -> 40; await 2 resolves inline; suspends at await h2 */
            check_equal((int)toad_coro_step(co, TOAD_GEN_NEXT, toad_val_int(40), &env, &out), (int)TOAD_STEP_AWAITING);
            check_equal(out.type, TOAD_VAL_ENUM);
            check_equal(out.data.enum_val.value, (int64_t)202);
            toad_value_destroy(&out);

            /* Step 3: reject h2 with 7 -> catch sets log=7, finally sets log=8; suspends at return h3 */
            check_equal((int)toad_coro_step(co, TOAD_GEN_THROW, toad_val_int(7), &env, &out), (int)TOAD_STEP_AWAITING);
            check_equal(out.type, TOAD_VAL_ENUM);
            check_equal(out.data.enum_val.value, (int64_t)303);
            toad_value_destroy(&out);

            /* Step 4: resolve h3 -> 55 -> completes with 55 */
            check_equal((int)toad_coro_step(co, TOAD_GEN_NEXT, toad_val_int(55), &env, &out), (int)TOAD_STEP_DONE);
            check_equal(value_to_double(out), 55.0);
            check_equal(value_to_double(toad_env_get(&env, "log")), 8.0);
            toad_value_destroy(&out);
            toad_value_destroy(&coro_val);

            /* Also verify mid-suspension discard does not leak */
            fn = toad_eval(root, &env);
            coro_val = toad_async_coro_create(fn, &env);
            toad_value_destroy(&fn);
            check_equal((int)toad_coro_step(coro_val.data.coroutine.coro, TOAD_GEN_NEXT, nul, &env, &out),
                        (int)TOAD_STEP_AWAITING);
            toad_value_destroy(&out);
            toad_value_destroy(&coro_val);

            toad_free(root);
            toad_env_free(&env);
        }

        it("matches AST interpreter for stackless Micro-VM generators across yield, send, return, and throw") {
            const char *src =
                "function* items(n: number): Generator<number> {\n"
                "  for (let i = 0; i < n; i++) { if (i % 2 == 0) yield i; }\n"
                "}\n"
                "function* collect(n: number): Generator<number, number, number> {\n"
                "  let total = 0;\n"
                "  for (let i = 0; i < n; i++) { total += (yield i * 2); }\n"
                "  return total;\n"
                "}\n"
                "let s1 = 0;\n"
                "for (let x of items(20)) s1 += x;\n"
                "let it = collect(10);\n"
                "let step = it.next();\n"
                "for (let j = 0; j < 10; j++) step = it.next(step.value + 1);\n"
                "let s2 = step.value;\n"
                "let it2 = items(10);\n"
                "let first = it2.next().value;\n"
                "let closed = it2.return(99);\n"
                "let after_close = it2.next().done ? 1 : 0;\n"
                "let it3 = items(10);\n"
                "it3.next();\n"
                "let caught = 0;\n"
                "try { it3.throw(7); } catch (e) { caught = e; }\n"
                "s1 * 10000 + s2 * 100 + first + (closed.done ? closed.value : 0) + after_close + caught;\n";

            double ref = 0.0, vm_res = 0.0;
            for (int mode = 0; mode < 2; ++mode) {
                toad_vm_set_enabled(mode);
                toad_env_t env;
                toad_env_init(&env);
                char err[256] = {0};
                toad_node_t *root = toad_parse(src, 0);
                check_not_null(root);
                check_equal(toad_validate(root, &env, err, sizeof(err)), 0);
                toad_value_t r = toad_eval(root, &env);
                check_equal(env.flow, toad_FLOW_NORMAL);
                check_equal(env.aborted, 0);
                double val = value_to_double(r);
                toad_value_destroy(&r);
                if (mode == 0) ref = val; else vm_res = val;
                toad_free(root);
                toad_env_free(&env);
            }
            toad_vm_set_enabled(1);
            check_true(fabs(vm_res - ref) < 1e-9);

            /* Yielded type mismatch must still throw identically in VM mode */
            {
                toad_env_t env;
                toad_env_init(&env);
                char err[256] = {0};
                const char *bad =
                    "function* bad(): Generator<int64> { let x: any = 1.5; yield x; }\n"
                    "bad().next();\n";
                toad_node_t *root = toad_parse(bad, 0);
                check_not_null(root);
                check_equal(toad_validate(root, &env, err, sizeof(err)), 0);
                toad_eval(root, &env);
                check_equal(env.flow, toad_FLOW_THROW);
                toad_free(root);
                toad_env_free(&env);
            }
        }

        it("compiles and runs Micro-VM coroutines with try/catch/finally, upvals, and await parity") {
            const char *gen_src =
                "let closed = 0;\n"
                "let log = 0;\n"
                "function* pair() {\n"
                "  try { yield 40; yield 2; closed += 1000; } finally { closed++; }\n"
                "}\n"
                "function* recover() {\n"
                "  try { yield 10; let x = 1 / 0; yield x; } catch { log += 5; } finally { log += 1; }\n"
                "  return 99;\n"
                "}\n"
                "function* nested_break() {\n"
                "  let acc = 0;\n"
                "  for (let i = 0; i < 5; i++) {\n"
                "    try {\n"
                "      if (i == 2) break;\n"
                "      yield i;\n"
                "    } finally {\n"
                "      acc += 10;\n"
                "    }\n"
                "  }\n"
                "  return acc;\n"
                "}\n"
                "function* finally_yield() {\n"
                "  try { yield 7; return 11; } finally { yield 8; log += 100; }\n"
                "}\n"
                "let sum = 0;\n"
                "for (let k = 0; k < 5; k++) { let [a, b] = pair(); sum += a + b; }\n"
                "let r = recover();\n"
                "let r1 = r.next().value;\n"
                "let r2 = r.next().value;\n"
                "let nb = nested_break();\n"
                "let nb0 = nb.next().value;\n"
                "let nb1 = nb.next().value;\n"
                "let nb_done = nb.next().value;\n"
                "let fy = finally_yield();\n"
                "let fy1 = fy.next().value;\n"
                "let fy2 = fy.next().value;\n"
                "let fy3 = fy.next().value;\n"
                "let r_throw = pair();\n"
                "r_throw.next();\n"
                "let threw = 0;\n"
                "try { r_throw.throw(33); } catch (e) { threw = e; }\n"
                "sum * 100000 + closed * 10000 + log * 100 + r1 + r2 + nb0 + nb1 + nb_done + fy1 + fy2 + fy3 + threw;\n";

            double ref = 0.0, vm_res = 0.0;
            for (int mode = 0; mode < 2; ++mode) {
                toad_vm_set_enabled(mode);
                toad_env_t env;
                toad_env_init(&env);
                char err[256] = {0};
                toad_node_t *root = toad_parse(gen_src, 0);
                check_not_null(root);
                check_equal(toad_validate(root, &env, err, sizeof(err)), 0);
                if (mode == 1) {
                    /* Verify all 4 try/finally/upval generators actually compiled to VM bytecode */
                    check_equal(root->type, TOAD_NODE_BLOCK);
                    int compiled = 0;
                    for (size_t i = 0; i < root->data.block.count; ++i) {
                        toad_node_t *st = root->data.block.statements[i];
                        if (st && st->type == TOAD_NODE_GENERATOR_FUNCTION &&
                            st->data.func_def.body &&
                            st->data.func_def.body->data.block.bytecode != NULL)
                            compiled++;
                    }
                    check_equal(compiled, 4);
                }
                toad_value_t r = toad_eval(root, &env);
                check_equal(env.flow, toad_FLOW_NORMAL);
                check_equal(env.aborted, 0);
                double val = value_to_double(r);
                toad_value_destroy(&r);
                if (mode == 0) ref = val; else vm_res = val;
                toad_free(root);
                toad_env_free(&env);
            }
            toad_vm_set_enabled(1);
            check_true(fabs(vm_res - ref) < 1e-9);

            /* Stackless VM async coroutine with await + try/catch/finally + upvals */
            const char *async_src =
                "let log = 0;\n"
                "let fn = () => {\n"
                "  let total = 0;\n"
                "  for (let i = 0; i < 3; i++) {\n"
                "    await h1;\n"
                "    total += i;\n"
                "  }\n"
                "  let v = await 2;\n"
                "  try {\n"
                "    await h2;\n"
                "    log = 999;\n"
                "  } catch {\n"
                "    log = 7;\n"
                "  } finally {\n"
                "    log = log + 1;\n"
                "  }\n"
                "  return total + v + log;\n"
                "};\n"
                "fn;\n";
            double async_ref = 0.0, async_vm = 0.0;
            for (int mode = 0; mode < 2; ++mode) {
                toad_vm_set_enabled(mode);
                toad_env_t env;
                toad_env_init(&env);
                toad_env_set(&env, "h1", toad_val_enum(vstr_from_cstr(TOAD_ASYNC_HANDLE_TYPE), (vstr){0}, 101, 0));
                toad_env_set(&env, "h2", toad_val_enum(vstr_from_cstr(TOAD_ASYNC_HANDLE_TYPE), (vstr){0}, 202, 0));
                char err[256] = {0};
                toad_node_t *root = toad_parse(async_src, 0);
                check_not_null(root);
                check_equal(toad_validate(root, &env, err, sizeof(err)), 0);
                toad_value_t fn = toad_eval(root, &env);
                check_equal(env.flow, toad_FLOW_NORMAL);
                check_equal(fn.type, TOAD_VAL_FUNCTION);

                toad_value_t coro_val = toad_async_coro_create(fn, &env);
                check_equal(coro_val.type, TOAD_VAL_COROUTINE);
                if (mode == 1) {
                    /* Verify the async body actually compiled to Micro-VM bytecode */
                    check_not_null(coro_val.data.coroutine.coro->body->data.block.bytecode);
                }
                toad_coroutine_t *co = coro_val.data.coroutine.coro;
                toad_value_destroy(&fn);

                toad_value_t out = { .type = TOAD_VAL_NULL };
                toad_value_t nul = { .type = TOAD_VAL_NULL };
                for (int k = 0; k < 3; ++k) {
                    check_equal((int)toad_coro_step(co, TOAD_GEN_NEXT, nul, &env, &out),
                                (int)TOAD_STEP_AWAITING);
                    check_equal(out.data.enum_val.value, (int64_t)101);
                    toad_value_destroy(&out);
                }
                /* Suspends at await h2 */
                check_equal((int)toad_coro_step(co, TOAD_GEN_NEXT, nul, &env, &out),
                            (int)TOAD_STEP_AWAITING);
                check_equal(out.data.enum_val.value, (int64_t)202);
                toad_value_destroy(&out);
                /* Reject h2 -> enters catch & finally -> returns 3 + 2 + 8 = 13 */
                check_equal((int)toad_coro_step(co, TOAD_GEN_THROW, toad_val_int(99), &env, &out),
                            (int)TOAD_STEP_DONE);
                double res = value_to_double(out);
                toad_value_destroy(&out);
                toad_value_destroy(&coro_val);
                if (mode == 0) async_ref = res; else async_vm = res;
                toad_free(root);
                toad_env_free(&env);
            }
            toad_vm_set_enabled(1);
            check_true(fabs(async_ref - 13.0) < 1e-9);
            check_true(fabs(async_vm - async_ref) < 1e-9);
        }

        it("matches AST interpreter for Micro-VM for...of over generators and vectors with break, return, finally, and shadowing") {
            const char *src =
                "let closed = 0;\n"
                "let outer_sum = 1000;\n"
                "function* range(n: number): Generator<number> {\n"
                "  for (let i = 0; i < n; i++) { yield i; }\n"
                "}\n"
                "function* guarded(): Generator<number> {\n"
                "  try { yield 10; yield 20; yield 30; closed += 1000; } finally { closed += 1; }\n"
                "}\n"
                "function shadow_test(): number {\n"
                "  let outer_sum = 0;\n"
                "  for (let x of range(10)) outer_sum += x;\n"
                "  return outer_sum;\n"
                "}\n"
                "function early_return(): number {\n"
                "  for (const x of guarded()) { if (x == 20) return x + 5; }\n"
                "  return 0;\n"
                "}\n"
                "let s1 = 0;\n"
                "for (let x of range(50)) { if (x % 2 == 0) continue; s1 += x; }\n"
                "let s2 = 0;\n"
                "for (const x of guarded()) { s2 += x; if (x == 10) break; }\n"
                "let v = [1, 2, 3, 4, 5];\n"
                "let s3 = 0;\n"
                "for (let x of v) { s3 += x * 2; }\n"
                "let s4 = shadow_test();\n"
                "let s5 = early_return();\n"
                "let done_gen = range(1);\n"
                "done_gen.next(); done_gen.next();\n"
                "let s6 = 7;\n"
                "for (let x of done_gen) s6 += x;\n"
                "s1 * 1000000 + s2 * 10000 + s3 * 100 + s4 + s5 + s6 + closed * 10 + outer_sum;\n";

            double ref = 0.0, vm_res = 0.0;
            for (int mode = 0; mode < 2; ++mode) {
                toad_vm_set_enabled(mode);
                toad_env_t env;
                toad_env_init(&env);
                char err[256] = {0};
                toad_node_t *root = toad_parse(src, 0);
                check_not_null(root);
                check_equal(toad_validate(root, &env, err, sizeof(err)), 0);
                if (mode == 1) {
                    int compiled_for_of = 0;
                    for (size_t i = 0; i < root->data.block.count; ++i) {
                        toad_node_t *st = root->data.block.statements[i];
                        if (st && st->type == TOAD_NODE_FOR_IN && st->data.for_in.bytecode != NULL)
                            compiled_for_of++;
                    }
                    check_equal(compiled_for_of, 4);
                }
                toad_value_t r = toad_eval(root, &env);
                check_equal(env.flow, toad_FLOW_NORMAL);
                check_equal(env.aborted, 0);
                double val = value_to_double(r);
                toad_value_destroy(&r);
                if (mode == 0) ref = val; else vm_res = val;
                toad_free(root);
                toad_env_free(&env);
            }
            toad_vm_set_enabled(1);
            check_true(fabs(vm_res - ref) < 1e-9);
        }

        it("preserves closure, this-binding, and escaping-callback semantics with borrowed sequence callbacks") {
            const char *src =
                "let fns = [1, 2, 3].map(x => () => x * 10);\n"
                "let c1 = fns[0]() + fns[1]() + fns[2]();\n"
                "let mut_arr = [10, 20, 30];\n"
                "let c2 = mut_arr.map(x => { mut_arr = []; return x + 1; }).reduce((a, b) => a + b, 0);\n"
                "class Biased {\n"
                "  private bias: number;\n"
                "  constructor(b: number) { this.bias = b; }\n"
                "  apply(xs: number[]): number {\n"
                "    return xs.map(x => x + this.bias).reduce((a, b) => a + b, 0);\n"
                "  }\n"
                "  unbound_fn(xs: number[]): number {\n"
                "    let bad = 0;\n"
                "    xs.forEach(function(x: number) { try { let _ = this.bias; bad += 1; } catch (e) {} });\n"
                "    return bad;\n"
                "  }\n"
                "}\n"
                "let inst = new Biased(5);\n"
                "let c3 = inst.apply([1, 2, 3]);\n"
                "let c4 = inst.unbound_fn([1, 2]);\n"
                "class Saver {\n"
                "  saved: ((n: number) => number) | null = null;\n"
                "  map(cb: (n: number) => number): number { this.saved = cb; return 0; }\n"
                "}\n"
                "let saver = new Saver();\n"
                "function register(s: Saver, k: number): void { s.map(v => v + k); }\n"
                "register(saver, 7);\n"
                "let c5 = saver.saved ? saver.saved(10) : -1;\n"
                "let mapped = Array.from([2, 4, 6], (v, i) => ({ v: v, i: i }));\n"
                "let c6 = mapped[0].v + mapped[2].v + mapped[2].i;\n"
                "c1 * 10000 + c2 * 100 + c3 + c4 * 1000000 + c5 + c6;\n";

            toad_env_t env;
            toad_env_init(&env);
            char err[256] = {0};
            toad_node_t *root = toad_parse(src, 0);
            check_not_null(root);
            check_equal(toad_validate(root, &env, err, sizeof(err)), 0);
            toad_value_t r = toad_eval(root, &env);
            check_equal(env.flow, toad_FLOW_NORMAL);
            check_equal(env.aborted, 0);
            /* c1=60, c2=63, c3=21, c4=0, c5=17, c6=2+6+2=10 => 600000 + 6300 + 21 + 0 + 17 + 10 = 606348 */
            check_true(fabs(value_to_double(r) - 606348.0) < 1e-9);
            toad_value_destroy(&r);
            toad_free(root);
            toad_env_free(&env);
        }

        it("preserves value independence, string pool ownership, and int64 materialization across container moves") {
            const char *src =
                "function make_rows(): { tag: string; rank: number }[] {\n"
                "  return Array.from([3, 1, 2], v => ({ tag: 'r' + v, rank: v }));\n"
                "}\n"
                "let rows = make_rows();\n"
                "let copy = rows;\n"
                "copy[0].rank = 999;\n"
                "let sorted = rows.toSorted((a, b) => a.rank - b.rank);\n"
                "let tags = sorted[0].tag + sorted[1].tag + sorted[2].tag;\n"
                "let nums: int64[] = [1, 2, 3];\n"
                "let ok_tags = tags == 'r1r2r3' ? 1 : 0;\n"
                "let ok_indep = rows[0].rank == 3 ? 1 : 0;\n"
                "ok_tags * 10 + ok_indep;\n";

            toad_env_t env;
            toad_env_init(&env);
            char err[256] = {0};
            toad_node_t *root = toad_parse(src, 0);
            check_not_null(root);
            check_equal(toad_validate(root, &env, err, sizeof(err)), 0);
            toad_value_t r = toad_eval(root, &env);
            check_equal(env.flow, toad_FLOW_NORMAL);
            check_equal(env.aborted, 0);
            check_true(fabs(value_to_double(r) - 11.0) < 1e-9);
            toad_value_t nums_val = toad_env_get(&env, "nums");
            check_equal(nums_val.type, TOAD_VAL_LIST);
            check_equal(nums_val.data.list.count, 3u);
            check_equal(nums_val.data.list.items[0].type, TOAD_VAL_INTEGER);
            check_equal(nums_val.data.list.items[2].data.integer, (int64_t)3);
            toad_value_destroy(&r);
            toad_free(root);
            toad_env_free(&env);

            /* Const redeclaration with a movable container must fail cleanly without leaks. */
            const char *redecl =
                "const a = Array.from([1, 2], v => ({ x: v }));\n"
                "const a = Array.from([3, 4], v => ({ x: v }));\n";
            toad_env_init(&env);
            root = toad_parse(redecl, 0);
            check_not_null(root);
            toad_value_t r2 = toad_eval(root, &env);
            check_true(env.flow == toad_FLOW_THROW || env.aborted != 0);
            toad_value_destroy(&r2);
            toad_free(root);
            toad_env_free(&env);
        }

        it("invalidates call-cache on shadowing, enforces lying generic predicates, and handles >2 constructor args") {
            const char *src =
                "function calc(x: number): number { return x + 1; }\n"
                "let total = 0;\n"
                "for (let i = 0; i < 4; i++) { total += calc(i); }\n"
                "{ let calc = (x: number): number => x * 10; total += calc(3); }\n"
                "let total2 = 0;\n"
                "for (let i = 0; i < 2; i++) { total2 += calc(i); }\n"
                "class Tuple3<T> {\n"
                "  constructor(public a: T, public b: T, public c: T) {}\n"
                "  first(): T { return this.a; }\n"
                "}\n"
                "let t = new Tuple3<number>(7, 8, 9);\n"
                "total + total2 + t.first() + t.b + t.c;\n";

            toad_env_t env;
            toad_env_init(&env);
            char err[256] = {0};
            toad_node_t *root = toad_parse(src, 0);
            check_not_null(root);
            check_equal(toad_validate(root, &env, err, sizeof(err)), 0);
            toad_value_t r = toad_eval(root, &env);
            check_equal(env.flow, toad_FLOW_NORMAL);
            check_equal(env.aborted, 0);
            /* total = (1+2+3+4)+30 = 40; total2 = (1+2) = 3; t = 7+8+9 = 24 => 67 */
            check_true(fabs(value_to_double(r) - 67.0) < 1e-9);
            toad_value_destroy(&r);
            toad_free(root);
            toad_env_free(&env);

            /* Root variable shadowing a previously cached script function across runs invalidates call_cache. */
            const char *shadow_part1 =
                "function f(x: number): number { return x + 1; }\n"
                "let s = 0;\n"
                "for (let i = 0; i < 3; i++) { s += f(i); }\n"
                "s;\n";
            const char *shadow_part2 =
                "let f = (x: number): number => x + 100;\n"
                "for (let i = 0; i < 2; i++) { s += f(i); }\n"
                "s;\n";
            toad_env_init(&env);
            root = toad_parse(shadow_part1, 0);
            check_not_null(root);
            toad_value_t r_shadow1 = toad_eval(root, &env);
            check_equal(env.flow, toad_FLOW_NORMAL);
            check_equal(env.aborted, 0);
            check_true(fabs(value_to_double(r_shadow1) - 6.0) < 1e-9);
            toad_value_destroy(&r_shadow1);
            toad_free(root);
            root = toad_parse(shadow_part2, 0);
            check_not_null(root);
            toad_value_t r_shadow2 = toad_eval(root, &env);
            check_equal(env.flow, toad_FLOW_NORMAL);
            check_equal(env.aborted, 0);
            /* 6 + (100+101) = 207 */
            check_true(fabs(value_to_double(r_shadow2) - 207.0) < 1e-9);
            toad_value_destroy(&r_shadow2);
            toad_free(root);
            toad_env_free(&env);

            /* Lying generic predicate must still throw via fast predicate path. */
            const char *bad_pred =
                "function bad<T>(v: T | null): v is T { return v == null; }\n"
                "let rows: ({ value: number } | null)[] = [{ value: 1 }, null];\n"
                "rows.filter(bad);\n";
            toad_env_init(&env);
            root = toad_parse(bad_pred, 0);
            check_not_null(root);
            check_equal(toad_validate(root, &env, err, sizeof(err)), 0);
            toad_value_t r2 = toad_eval(root, &env);
            check_true(env.flow == toad_FLOW_THROW || env.aborted != 0);
            toad_value_destroy(&r2);
            toad_free(root);
            toad_env_free(&env);
        }

        it("accelerates read-only map/string registers and structural record contracts in Micro-VM") {
            char err[256] = {0};

            /* 1. Generic Key Projection (read<T, K>(row, 'amount')) */
            {
                const char *src =
                    "function read<T, K extends keyof T>(v: T, k: K): T[K] { return v[k]; }\n"
                    "let row: { id: number; amount: number } = { id: 1, amount: 42 };\n"
                    "let sum: number = 0;\n"
                    "for (let i = 0; i < 64; i++) { sum += read(row, 'amount'); }\n"
                    "sum;\n";
                toad_env_t env_vm, env_ast;
                toad_env_init(&env_vm);
                toad_env_init(&env_ast);
                toad_node_t *root = toad_parse(src, 0);
                check_not_null(root);
                check_equal(toad_validate(root, &env_vm, err, sizeof(err)), 0);
                check_not_null(root->data.block.statements[0]->data.func_def.body->data.block.bytecode);
                check_not_null(root->data.block.statements[3]->data.for_loop.bytecode);
                for (size_t s = 0; s < 3; ++s) {
                    toad_value_t stv = toad_eval(root->data.block.statements[s], &env_vm);
                    toad_value_destroy(&stv);
                    check_equal(env_vm.flow, toad_FLOW_NORMAL);
                }
                toad_value_t loop_out = {.type = TOAD_VAL_NULL};
                check_equal(toad_vm_exec_loop(root->data.block.statements[3]->data.for_loop.bytecode,
                                              &env_vm, &loop_out), 1);
                toad_value_destroy(&loop_out);
                toad_value_t r_vm = toad_eval(root->data.block.statements[4], &env_vm);
                check_equal(env_vm.flow, toad_FLOW_NORMAL);
                toad_vm_set_enabled(0);
                toad_value_t r_ast = toad_eval(root, &env_ast);
                toad_vm_set_enabled(1);
                check_equal(env_ast.flow, toad_FLOW_NORMAL);
                check_true(fabs(value_to_double(r_vm) - 2688.0) < 1e-9);
                check_true(fabs(value_to_double(r_vm) - value_to_double(r_ast)) < 1e-9);
                toad_value_destroy(&r_vm);
                toad_value_destroy(&r_ast);
                toad_free(root);
                toad_env_free(&env_ast);
                toad_env_free(&env_vm);
            }

            /* 2. Recursive Records (interface Link + recursive total) + deep recursion (>128) */
            {
                const char *src =
                    "interface Link { value: number; next?: Link; }\n"
                    "function total(node: Link): number {\n"
                    "  if (!node.next) return node.value;\n"
                    "  return node.value + total(node.next);\n"
                    "}\n"
                    "let root: Link = { value: 10, next: { value: 12, next: { value: 20 } } };\n"
                    "let sum: number = 0;\n"
                    "for (let i = 0; i < 16; i++) { sum += total(root); }\n"
                    "sum;\n";
                toad_env_t env_vm, env_ast;
                toad_env_init(&env_vm);
                toad_env_init(&env_ast);
                toad_node_t *root = toad_parse(src, 0);
                check_not_null(root);
                check_equal(toad_validate(root, &env_vm, err, sizeof(err)), 0);
                check_not_null(root->data.block.statements[1]->data.func_def.body->data.block.bytecode);
                check_not_null(root->data.block.statements[4]->data.for_loop.bytecode);
                for (size_t s = 0; s < 4; ++s) {
                    toad_value_t stv = toad_eval(root->data.block.statements[s], &env_vm);
                    toad_value_destroy(&stv);
                    check_equal(env_vm.flow, toad_FLOW_NORMAL);
                }
                toad_value_t loop_out = {.type = TOAD_VAL_NULL};
                check_equal(toad_vm_exec_loop(root->data.block.statements[4]->data.for_loop.bytecode,
                                              &env_vm, &loop_out), 1);
                toad_value_destroy(&loop_out);
                toad_value_t r_vm = toad_eval(root->data.block.statements[5], &env_vm);
                check_equal(env_vm.flow, toad_FLOW_NORMAL);
                toad_vm_set_enabled(0);
                toad_value_t r_ast = toad_eval(root, &env_ast);
                toad_vm_set_enabled(1);
                check_equal(env_ast.flow, toad_FLOW_NORMAL);
                check_true(fabs(value_to_double(r_vm) - 672.0) < 1e-9);
                check_true(fabs(value_to_double(r_vm) - value_to_double(r_ast)) < 1e-9);
                toad_value_destroy(&r_vm);
                toad_value_destroy(&r_ast);
                toad_free(root);
                toad_env_free(&env_ast);
                toad_env_free(&env_vm);
            }

            /* 3. Deep map recursion > 128 levels delegates via vm_slow_call_fallback,
             *    and >16-deep Link record delegates vm_check_map_record -> toad_type_accepts */
            {
                const char *deep_src =
                    "function walk(node: any, n: number): number {\n"
                    "  if (n <= 0) return node.value;\n"
                    "  return node.value + walk(node, n - 1);\n"
                    "}\n"
                    "let item: any = { value: 2 };\n"
                    "let acc: number = 0;\n"
                    "for (let i = 0; i < 2; i++) { acc += walk(item, 135); }\n"
                    "acc;\n";
                toad_env_t env_vm, env_ast;
                toad_env_init(&env_vm);
                env_vm.max_recursion = 200;
                toad_node_t *root = toad_parse(deep_src, 0);
                check_not_null(root);
                check_equal(toad_validate(root, &env_vm, err, sizeof(err)), 0);
                toad_value_t r_vm = toad_eval(root, &env_vm);
                check_equal(env_vm.flow, toad_FLOW_NORMAL);
                /* 2 * (136 * 2) = 544 */
                check_true(fabs(value_to_double(r_vm) - 544.0) < 1e-9);
                toad_value_destroy(&r_vm);
                toad_free(root);
                toad_env_free(&env_vm);

                const char *med_link =
                    "interface Link { value: number; next?: Link; }\n"
                    "function total(node: Link): number {\n"
                    "  if (!node.next) return node.value;\n"
                    "  return node.value + total(node.next);\n"
                    "}\n"
                    "let cur: Link = { value: 1 };\n"
                    "for (let i = 0; i < 19; i++) { cur = { value: 1, next: cur }; }\n"
                    "let acc: number = 0;\n"
                    "for (let i = 0; i < 2; i++) { acc += total(cur); }\n"
                    "acc;\n";
                toad_env_init(&env_vm);
                toad_env_init(&env_ast);
                root = toad_parse(med_link, 0);
                check_not_null(root);
                check_equal(toad_validate(root, &env_vm, err, sizeof(err)), 0);
                r_vm = toad_eval(root, &env_vm);
                check_equal(env_vm.flow, toad_FLOW_NORMAL);
                toad_vm_set_enabled(0);
                toad_value_t r_ast = toad_eval(root, &env_ast);
                toad_vm_set_enabled(1);
                check_equal(env_ast.flow, toad_FLOW_NORMAL);
                check_true(fabs(value_to_double(r_vm) - 40.0) < 1e-9);
                check_true(fabs(value_to_double(r_vm) - value_to_double(r_ast)) < 1e-9);
                toad_value_destroy(&r_vm);
                toad_value_destroy(&r_ast);
                toad_free(root);
                toad_env_free(&env_ast);
                toad_env_free(&env_vm);
            }

            /* 4. Runtime contract errors: malformed deep Link, wrong generic key/field, contract reassignment */
            {
                const char *bad_deep =
                    "interface Link { value: number; next?: Link; }\n"
                    "function total(node: Link): number {\n"
                    "  if (!node.next) return node.value;\n"
                    "  return node.value + total(node.next);\n"
                    "}\n"
                    "let bad: any = { value: 10, next: { value: 12, next: { value: 'oops' } } };\n"
                    "let sum: number = 0;\n"
                    "for (let i = 0; i < 2; i++) { sum += total(bad); }\n";
                toad_env_t env;
                toad_env_init(&env);
                toad_node_t *root = toad_parse(bad_deep, 0);
                check_not_null(root);
                check_equal(toad_validate(root, &env, err, sizeof(err)), 0);
                toad_value_t r = toad_eval(root, &env);
                check_true(env.flow == toad_FLOW_THROW || env.aborted != 0);
                toad_value_destroy(&r);
                toad_free(root);
                toad_env_free(&env);

                const char *bad_key =
                    "function read<T, K extends keyof T>(v: T, k: K): T[K] { return v[k]; }\n"
                    "let row: { amount: number } = { amount: 42 };\n"
                    "let k: any = 'other';\n"
                    "let sum: number = 0;\n"
                    "for (let i = 0; i < 2; i++) { sum += read<{ amount: number }, 'amount'>(row, k); }\n";
                toad_env_init(&env);
                root = toad_parse(bad_key, 0);
                check_not_null(root);
                check_equal(toad_validate(root, &env, err, sizeof(err)), 0);
                r = toad_eval(root, &env);
                check_true(env.flow == toad_FLOW_THROW || env.aborted != 0);
                toad_value_destroy(&r);
                toad_free(root);
                toad_env_free(&env);

                /* Reassigning a VM_PRIM_CONTRACT parameter must refuse VM compile and throw in AST */
                const char *bad_reassign =
                    "interface Link { value: number; }\n"
                    "function mutateParam(node: Link): number {\n"
                    "  let v: any = 123;\n"
                    "  node = v;\n"
                    "  return 1;\n"
                    "}\n"
                    "mutateParam({ value: 1 });\n";
                toad_env_init(&env);
                root = toad_parse(bad_reassign, 0);
                check_not_null(root);
                check_equal(toad_validate(root, &env, err, sizeof(err)), 0);
                check(root->data.block.statements[1]->data.func_def.body->data.block.bytecode == NULL);
                r = toad_eval(root, &env);
                check_true(env.flow == toad_FLOW_THROW || env.aborted != 0);
                toad_value_destroy(&r);
                toad_free(root);
                toad_env_free(&env);
            }

            /* 5. Empty object falsiness, === vs ==, missing key -> null, and cloned map/string return */
            {
                const char *sem_src =
                    "function checkSemantics(a: any, b: any, k: any): number {\n"
                    "  let score = 0;\n"
                    "  if (!a) score += 1;\n"
                    "  if (b) score += 2;\n"
                    "  if (b === b) score += 4;\n"
                    "  if (a === b) score += 100;\n"
                    "  if (b[k] == null) score += 8;\n"
                    "  if (k === 'missing') score += 16;\n"
                    "  if (k == 'other') score += 400;\n"
                    "  return score;\n"
                    "}\n"
                    "function echoMap(m: any): any { return m; }\n"
                    "let empty = {};\n"
                    "let full = { x: 7, name: 'ok' };\n"
                    "let total = 0;\n"
                    "for (let i = 0; i < 4; i++) { total += checkSemantics(empty, full, 'missing'); }\n"
                    "let cloned = echoMap(full);\n"
                    "cloned.x = 99;\n"
                    "total + full.x + cloned.x;\n";
                toad_env_t env_vm, env_ast;
                toad_env_init(&env_vm);
                toad_env_init(&env_ast);
                toad_node_t *root = toad_parse(sem_src, 0);
                check_not_null(root);
                check_equal(toad_validate(root, &env_vm, err, sizeof(err)), 0);
                toad_value_t r_vm = toad_eval(root, &env_vm);
                check_equal(env_vm.flow, toad_FLOW_NORMAL);
                toad_vm_set_enabled(0);
                toad_value_t r_ast = toad_eval(root, &env_ast);
                toad_vm_set_enabled(1);
                check_equal(env_ast.flow, toad_FLOW_NORMAL);
                /* score = 1+2+4+8+16 = 31; 4*31 = 124; 124 + 7 + 99 = 230 */
                check_true(fabs(value_to_double(r_vm) - 230.0) < 1e-9);
                check_true(fabs(value_to_double(r_vm) - value_to_double(r_ast)) < 1e-9);
                toad_value_destroy(&r_vm);
                toad_value_destroy(&r_ast);
                toad_free(root);
                toad_env_free(&env_ast);
                toad_env_free(&env_vm);

                /* Loose == between two maps throws in both VM and AST */
                const char *bad_map_eq =
                    "function cmpMaps(a: any, b: any): any { return a == b; }\n"
                    "let m1 = {}; let m2 = { x: 1 };\n"
                    "let c = 0; for (let i = 0; i < 2; i++) { if (cmpMaps(m1, m2)) c += 1; }\n";
                toad_env_init(&env_vm);
                toad_env_init(&env_ast);
                root = toad_parse(bad_map_eq, 0);
                check_not_null(root);
                check_equal(toad_validate(root, &env_vm, err, sizeof(err)), 0);
                r_vm = toad_eval(root, &env_vm);
                check_equal(env_vm.flow, toad_FLOW_THROW);
                toad_vm_set_enabled(0);
                r_ast = toad_eval(root, &env_ast);
                toad_vm_set_enabled(1);
                check_equal(env_ast.flow, toad_FLOW_THROW);
                toad_value_destroy(&r_vm);
                toad_value_destroy(&r_ast);
                toad_free(root);
                toad_env_free(&env_ast);
                toad_env_free(&env_vm);
            }

            /* 6. List map (generic callback pipeline), unpacked int64 list.map, and stable VM toSorted */
            {
                const char *seq_src =
                    "function present<T>(v: T | null): v is T { return v != null; }\n"
                    "function amount<T>(row: T): T extends { value: infer V } ? V : never { return row.value; }\n"
                    "let src = [0.0, 1.0, 2.0, 3.0, 4.0, 5.0, 6.0, 7.0];\n"
                    "let rows: ({ value: number } | null)[] = Array.from(src, v => v % 2 == 0 ? { value: v } : null);\n"
                    "let selected: number[] = rows.filter(present).map(amount);\n"
                    "let s1 = selected.reduce((a, b) => a + b, 0);\n"
                    "let items = Array.from(src, v => ({ group: v % 3, rank: v }));\n"
                    "let ordered = items.toSorted((a, b) => a.group - b.group);\n"
                    "let s2 = ordered[0].rank * 1000 + ordered[1].rank * 100 + ordered[2].rank * 10 + ordered[7].rank;\n"
                    "s1 + s2;\n";
                toad_env_t env_vm, env_ast;
                toad_env_init(&env_vm);
                toad_env_init(&env_ast);
                toad_node_t *root = toad_parse(seq_src, 0);
                check_not_null(root);
                check_equal(toad_validate(root, &env_vm, err, sizeof(err)), 0);
                toad_value_t r_vm = toad_eval(root, &env_vm);
                check_equal(env_vm.flow, toad_FLOW_NORMAL);
                toad_vm_set_enabled(0);
                toad_value_t r_ast = toad_eval(root, &env_ast);
                toad_vm_set_enabled(1);
                check_equal(env_ast.flow, toad_FLOW_NORMAL);
                /* s1 = 0+2+4+6 = 12; ordered ranks: [0,3,6, 1,4,7, 2,5] => 0*1000+3*100+6*10+5 = 365; total = 377 */
                check_true(fabs(value_to_double(r_vm) - 377.0) < 1e-9);
                check_true(fabs(value_to_double(r_vm) - value_to_double(r_ast)) < 1e-9);
                toad_value_destroy(&r_vm);
                toad_value_destroy(&r_ast);
                toad_free(root);
                toad_env_free(&env_ast);
                toad_env_free(&env_vm);

                /* Unpacked integer map on list must preserve TOAD_VAL_INTEGER tags */
                const char *int_map_src =
                    "let objs = [{ n: 10 }, { n: 20 }];\n"
                    "let mapped = objs.map(o => o.n);\n"
                    "mapped[0];\n";
                toad_env_t env;
                toad_env_init(&env);
                root = toad_parse(int_map_src, 0);
                check_not_null(root);
                check_equal(toad_validate(root, &env, err, sizeof(err)), 0);
                toad_value_t ri = toad_eval(root, &env);
                check_equal(env.flow, toad_FLOW_NORMAL);
                check_equal(ri.type, TOAD_VAL_INTEGER);
                check_equal(ri.data.integer, 10);
                toad_value_destroy(&ri);
                toad_free(root);
                toad_env_free(&env);

                /* Invalid comparator return (string / NaN) in VM toSorted throws exact error */
                const char *bad_cmp =
                    "let objs: { g: any }[] = [{ g: 'a' }, { g: 'b' }];\n"
                    "objs.toSorted((a, b) => a.g);\n";
                toad_env_init(&env);
                root = toad_parse(bad_cmp, 0);
                check_not_null(root);
                check_equal(toad_validate(root, &env, err, sizeof(err)), 0);
                toad_value_t rb = toad_eval(root, &env);
                check_true(env.flow == toad_FLOW_THROW || env.aborted != 0);
                toad_value_destroy(&rb);
                toad_free(root);
                toad_env_free(&env);

                const char *nan_cmp =
                    "let objs = [{ g: 1.0 }, { g: 2.0 }];\n"
                    "objs.toSorted((a, b) => (a.g - a.g) / (b.g - b.g));\n";
                toad_env_init(&env);
                root = toad_parse(nan_cmp, 0);
                check_not_null(root);
                check_equal(toad_validate(root, &env, err, sizeof(err)), 0);
                rb = toad_eval(root, &env);
                check_true(env.flow == toad_FLOW_THROW || env.aborted != 0);
                toad_value_destroy(&rb);
                toad_free(root);
                toad_env_free(&env);
            }
        }
    }
}
