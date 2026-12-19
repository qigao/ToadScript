#include "tinytest.h"

#include "../src/internal.h"
#include "../src/host/api_internal.h"
#include <toad/engine.h>

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

size_t ts_host_module_export_count(const toad_script_module_t *module);
const char *ts_host_module_export_name(const toad_script_module_t *module, size_t index);
uint32_t ts_host_module_export_arity(const toad_script_module_t *module, size_t index);
size_t ts_host_module_parse_count(const toad_script_module_t *module);
size_t ts_host_module_lower_count(const toad_script_module_t *module);
const char *ts_host_module_source(const toad_script_module_t *module);
const char *ts_host_module_name(const toad_script_module_t *module);
toad_script_status_t ts_host_module_execute_numeric(
    toad_script_module_t *module, size_t export_index, int use_jit,
    const double *args, size_t arg_count, double *out_result);
toad_script_status_t ts_host_module_execute_numeric_with_runtime(
    toad_script_module_t *module, toad_script_ctx_t *runtime_ctx,
    size_t export_index, int use_jit, const double *args, size_t arg_count,
    double *out_result);
toad_script_status_t ts_host_module_execute_initializer(
    toad_script_module_t *module, int use_jit);
toad_script_status_t ts_host_module_compile_test_parse_oom(
    toad_script_ctx_t *ctx, toad_script_string_view_t source,
    const toad_script_module_options_t *options, toad_script_result_t *result,
    toad_script_module_t **out_module);
toad_script_status_t ts_host_module_test_ast_usage(
    toad_node_t *root, const toad_script_module_options_t *options);

static toad_script_status_t noop_host(void *user_data,
                                       const toad_script_value_view_t *args,
                                       size_t arg_count,
                                       toad_script_host_result_builder_t *builder) {
  toad_script_value_view_t value = {.kind = TOAD_SCRIPT_VALUE_NUMBER};
  (void)user_data;
  (void)args;
  if (user_data) (*(size_t *)user_data)++;
  value.as.number = (double)arg_count;
  return toad_script_host_result_set_value(builder, &value);
}

static toad_script_status_t error_host(void *user_data,
                                        const toad_script_value_view_t *args,
                                        size_t arg_count,
                                        toad_script_host_result_builder_t *builder) {
  static const char message[] = "runtime failure";
  (void)args;
  (void)arg_count;
  if (user_data) (*(size_t *)user_data)++;
  return toad_script_host_result_set_error(
      builder, 77, (toad_script_string_view_t){message, sizeof(message) - 1});
}

static toad_script_status_t echo_numeric_host(
    void *user_data, const toad_script_value_view_t *args, size_t arg_count,
    toad_script_host_result_builder_t *builder) {
  toad_script_value_view_t value = {.kind = TOAD_SCRIPT_VALUE_NUMBER};
  if (!args || arg_count != 1 || args[0].kind != TOAD_SCRIPT_VALUE_NUMBER)
    return TOAD_SCRIPT_STATUS_INVALID_ARGUMENT;
  if (user_data) (*(size_t *)user_data)++;
  value.as.number = args[0].as.number;
  return toad_script_host_result_set_value(builder, &value);
}

static toad_script_status_t compile_text(toad_script_ctx_t *ctx,
                                           toad_script_result_t *result,
                                           const char *source,
                                           toad_script_module_options_t *options,
                                           toad_script_module_t **out_module) {
  toad_script_string_view_t view = {source, strlen(source)};
  return toad_script_module_compile(ctx, view, options, result, out_module);
}

static void destroy_fixture(toad_script_ctx_t *ctx, toad_script_result_t *result,
                            toad_script_module_t *module) {
  if (module) check_equal(toad_script_module_destroy(module, result),
                          TOAD_SCRIPT_STATUS_OK);
  toad_script_result_destroy(result);
  toad_script_free(ctx);
}

spec("Toad immutable Host modules") {
  it("copies source and module name and publishes ordered exports") {
    toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
    toad_script_result_t *result = NULL;
    toad_script_module_t *module = NULL;
    toad_script_module_options_t options;
    char source[96] = "function add(a, b) { return a + b; };export(\"add\");";
    char name[16] = "math";
    check_equal(toad_script_result_create(ctx, &result), TOAD_SCRIPT_STATUS_OK);
    toad_script_module_options_init(&options);
    options.module_name = (toad_script_string_view_t){name, strlen(name)};
    check_equal(compile_text(ctx, result, source, &options, &module),
                TOAD_SCRIPT_STATUS_OK);
    memset(source, 'x', strlen(source));
    memset(name, 'y', strlen(name));
    check_equal(ts_host_module_export_count(module), (size_t)1);
    check_equal(ts_host_module_export_name(module, 0), "add");
    check_equal(ts_host_module_export_arity(module, 0), (uint32_t)2);
    check_equal(ts_host_module_parse_count(module), (size_t)1);
    check_equal(ts_host_module_lower_count(module), (size_t)1);
    check_not_null(strstr(ts_host_module_source(module), "function add"));
    check_equal(ts_host_module_name(module), "math");
    destroy_fixture(ctx, result, module);
  }

  it("accepts a valid module with an empty export table") {
    toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
    toad_script_result_t *result = NULL;
    toad_script_module_t *module = NULL;
    toad_script_module_options_t options;
    check_equal(toad_script_result_create(ctx, &result), TOAD_SCRIPT_STATUS_OK);
    toad_script_module_options_init(&options);
    check_equal(compile_text(ctx, result, "value = 1;", &options, &module),
                TOAD_SCRIPT_STATUS_OK);
    check_equal(ts_host_module_export_count(module), (size_t)0);
    destroy_fixture(ctx, result, module);
  }

  it("rejects malformed and semantically invalid exports with compile errors") {
    static const char *const invalid[] = {
        "export(\"missing\");",
        "function f() { return 1; };export(\"f\");export(\"f\");",
        "name = \"f\";function f() { return 1; };export(name);",
        "function f() { return 1; };export(\"f\", 1);",
        "function f(a,b,c,d,e,f,g,h,i,j,k,l,m,n,o,p,q) { return 1; };export(\"f\");"};
    for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_result_t *result = NULL;
      toad_script_module_t *module = NULL;
      toad_script_module_options_t options;
      check_equal(toad_script_result_create(ctx, &result), TOAD_SCRIPT_STATUS_OK);
      toad_script_module_options_init(&options);
      check_equal(compile_text(ctx, result, invalid[i], &options, &module),
                  TOAD_SCRIPT_STATUS_VALIDATION_ERROR);
      check_null(module);
      destroy_fixture(ctx, result, NULL);
    }
  }

  it("accepts exported arities zero one and sixteen") {
    const char *source =
        "function z(){return 0;};function o(a){return a;};"
        "function s(a,b,c,d,e,f,g,h,i,j,k,l,m,n,o,p){return a;};"
        "export(\"z\");export(\"o\");export(\"s\");";
    toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
    toad_script_result_t *result = NULL;
    toad_script_module_t *module = NULL;
    toad_script_module_options_t options;
    check_equal(toad_script_result_create(ctx, &result), TOAD_SCRIPT_STATUS_OK);
    toad_script_module_options_init(&options);
    check_equal(compile_text(ctx, result, source, &options, &module), TOAD_SCRIPT_STATUS_OK);
    check_equal(ts_host_module_export_arity(module, 0), (uint32_t)0);
    check_equal(ts_host_module_export_arity(module, 1), (uint32_t)1);
    check_equal(ts_host_module_export_arity(module, 2), (uint32_t)16);
    destroy_fixture(ctx, result, module);
  }

  it("reports parse and export-validation source spans") {
    toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
    toad_script_result_t *result = NULL;
    toad_script_module_t *module = NULL;
    toad_script_module_options_t options;
    toad_script_error_info_t error = {.struct_size = sizeof(error)};
    check_equal(toad_script_result_create(ctx, &result), TOAD_SCRIPT_STATUS_OK);
    toad_script_module_options_init(&options);
    check_equal(compile_text(ctx, result, "value = 1;\nfunc broken(", &options, &module),
                TOAD_SCRIPT_STATUS_PARSE_ERROR);
    check_equal(toad_script_result_get_error(result, &error), TOAD_SCRIPT_STATUS_OK);
    check_equal(error.phase, TOAD_SCRIPT_ERROR_PHASE_COMPILE);
    check_equal(error.line, (uint32_t)2);
    check_greater(error.column, (uint32_t)0);
    check_equal(compile_text(ctx, result,
                             "function f(){return 1;};\nexport(\"missing\");",
                             &options, &module), TOAD_SCRIPT_STATUS_VALIDATION_ERROR);
    error.struct_size = sizeof(error);
    check_equal(toad_script_result_get_error(result, &error), TOAD_SCRIPT_STATUS_OK);
    check_equal(error.line, (uint32_t)2);
    check_greater(error.column, (uint32_t)0);
    destroy_fixture(ctx, result, NULL);
  }

  it("enforces source export and string quotas") {
    toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
    toad_script_result_t *result = NULL;
    toad_script_module_t *module = NULL;
    toad_script_module_options_t options;
    const char *source = "function add(a,b){return a+b;};export(\"add\");";
    check_equal(toad_script_result_create(ctx, &result), TOAD_SCRIPT_STATUS_OK);
    toad_script_module_options_init(&options);
    options.max_source_bytes = strlen(source) - 1;
    check_equal(compile_text(ctx, result, source, &options, &module),
                TOAD_SCRIPT_STATUS_LIMIT_EXCEEDED);
    toad_script_module_options_init(&options);
    options.max_exports = 0;
    check_equal(compile_text(ctx, result, source, &options, &module),
                TOAD_SCRIPT_STATUS_LIMIT_EXCEEDED);
    toad_script_module_options_init(&options);
    options.max_string_bytes = 2;
    check_equal(compile_text(ctx, result, source, &options, &module),
                TOAD_SCRIPT_STATUS_LIMIT_EXCEEDED);
    toad_script_module_options_init(&options);
    options.max_ast_nodes = 1;
    check_equal(compile_text(ctx, result, "a = 1;", &options, &module),
                TOAD_SCRIPT_STATUS_LIMIT_EXCEEDED);
    toad_script_module_options_init(&options);
    options.max_imports = 0;
    check_equal(compile_text(ctx, result, "import(\"x\");", &options, &module),
                TOAD_SCRIPT_STATUS_LIMIT_EXCEEDED);
    check_equal(compile_text(ctx, result, "x = `${import(\"x\")}`;", &options, &module),
                TOAD_SCRIPT_STATUS_LIMIT_EXCEEDED);
    destroy_fixture(ctx, result, NULL);
  }

  it("leaves registry mutable after failure and freezes it until module destroy") {
    toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
    toad_script_result_t *result = NULL;
    toad_script_module_t *module = NULL;
    toad_script_module_options_t options;
    toad_script_host_function_descriptor_t descriptor = {0};
    check_equal(toad_script_result_create(ctx, &result), TOAD_SCRIPT_STATUS_OK);
    toad_script_module_options_init(&options);
    check_equal(compile_text(ctx, result, "export(\"missing\");", &options, &module),
                TOAD_SCRIPT_STATUS_VALIDATION_ERROR);
    descriptor.struct_size = sizeof(descriptor);
    descriptor.name = (toad_script_string_view_t){"host_a", 6};
    check_equal(toad_script_context_register_host_function(
                    ctx, &descriptor, noop_host, NULL, result), TOAD_SCRIPT_STATUS_OK);
    check_equal(compile_text(ctx, result, "function f(){return 1;};export(\"f\");",
                             &options, &module), TOAD_SCRIPT_STATUS_OK);
    descriptor.name = (toad_script_string_view_t){"host_b", 6};
    check_equal(toad_script_context_register_host_function(
                    ctx, &descriptor, noop_host, NULL, result),
                TOAD_SCRIPT_STATUS_INVALID_STATE);
    check_equal(toad_script_module_destroy(module, result), TOAD_SCRIPT_STATUS_OK);
    module = NULL;
    check_equal(toad_script_context_register_host_function(
                    ctx, &descriptor, noop_host, NULL, result), TOAD_SCRIPT_STATUS_OK);
    destroy_fixture(ctx, result, NULL);
  }

  it("resolves registered host callsites during compile") {
    toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
    toad_script_result_t *result = NULL;
    toad_script_module_t *module = NULL;
    toad_script_module_options_t options;
    toad_script_host_function_descriptor_t descriptor = {
        .struct_size = sizeof(descriptor), .min_arity = 1, .max_arity = 1,
        .name = {"host_count", 10}};
    check_equal(toad_script_result_create(ctx, &result), TOAD_SCRIPT_STATUS_OK);
    check_equal(toad_script_context_register_host_function(
                    ctx, &descriptor, noop_host, NULL, result), TOAD_SCRIPT_STATUS_OK);
    toad_script_module_options_init(&options);
    check_equal(compile_text(ctx, result,
                             "function f(a){return host_count(a);};export(\"f\");",
                             &options, &module), TOAD_SCRIPT_STATUS_OK);
    destroy_fixture(ctx, result, module);
  }

  it("executes one lowered artifact through interpreter then JIT") {
    toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
    toad_script_result_t *result = NULL;
    toad_script_module_t *module = NULL;
    toad_script_module_options_t options;
    double args[2] = {20.0, 22.0};
    double interp = 0.0;
    double jit = 0.0;
    toad_script_module_options_init(&options);
    check_equal(toad_script_result_create(ctx, &result), TOAD_SCRIPT_STATUS_OK);
    check_equal(compile_text(ctx, result,
                             "function add(a,b){return a+b;};export(\"add\");",
                             &options, &module), TOAD_SCRIPT_STATUS_OK);
    check_equal(ts_host_module_execute_numeric(module, 0, 0, args, 2, &interp),
                TOAD_SCRIPT_STATUS_OK);
    check_equal(ts_host_module_execute_numeric(module, 0, 1, args, 2, &jit),
                TOAD_SCRIPT_STATUS_OK);
    check_equal(interp, 42.0);
    check_equal(jit, 42.0);
    check_equal(ts_host_module_lower_count(module), (size_t)1);
    destroy_fixture(ctx, result, module);
  }

  it("retains named MIR bindings across repeated interpreter and JIT lifetimes") {
    const char *source =
        "function named(input){let local_value=input+1;"
        "local_value=local_value*2;return local_value;};export(\"named\");";

    for (int lifetime = 0; lifetime < 4; ++lifetime) {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_result_t *result = NULL;
      toad_script_module_t *module = NULL;
      toad_script_module_options_t options;
      double arg = (double)(lifetime + 1);
      double interp = 0.0;
      double jit = 0.0;

      toad_script_module_options_init(&options);
      check_not_null(ctx);
      check_equal(toad_script_result_create(ctx, &result),
                  TOAD_SCRIPT_STATUS_OK);
      check_equal(compile_text(ctx, result, source, &options, &module),
                  TOAD_SCRIPT_STATUS_OK);
      check_equal(ts_host_module_execute_numeric(
                      module, 0, 0, &arg, 1, &interp),
                  TOAD_SCRIPT_STATUS_OK);
      check_equal(ts_host_module_execute_numeric(
                      module, 0, 1, &arg, 1, &jit),
                  TOAD_SCRIPT_STATUS_OK);
      check_equal(interp, (arg + 1.0) * 2.0);
      check_equal(jit, (arg + 1.0) * 2.0);
      destroy_fixture(ctx, result, module);
    }
  }

  it("rejects under and over arity before touching MIR argument storage") {
    toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
    toad_script_result_t *result = NULL;
    toad_script_module_t *module = NULL;
    toad_script_module_options_t options;
    double args[3] = {1, 2, 3};
    double output = 99;
    toad_script_module_options_init(&options);
    check_equal(toad_script_result_create(ctx, &result), TOAD_SCRIPT_STATUS_OK);
    check_equal(compile_text(ctx, result,
                             "function add(a,b){return a+b;};export(\"add\");",
                             &options, &module), TOAD_SCRIPT_STATUS_OK);
    for (int jit = 0; jit <= 1; ++jit) {
      output = 99;
      check_equal(ts_host_module_execute_numeric(module, 0, jit, args, 1, &output),
                  TOAD_SCRIPT_STATUS_INVALID_ARGUMENT);
      check_equal(output, 99.0);
      check_equal(ts_host_module_execute_numeric(module, 0, jit, args, 3, &output),
                  TOAD_SCRIPT_STATUS_INVALID_ARGUMENT);
      check_equal(output, 99.0);
    }
    destroy_fixture(ctx, result, module);
  }

  it("executes arity sixteen safely through interpreter and JIT") {
    const char *source =
        "function sum(a,b,c,d,e,f,g,h,i,j,k,l,m,n,o,p){"
        "return a+b+c+d+e+f+g+h+i+j+k+l+m+n+o+p;};export(\"sum\");";
    toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
    toad_script_result_t *result = NULL;
    toad_script_module_t *module = NULL;
    toad_script_module_options_t options;
    double args[17];
    double output = 0;
    for (size_t i = 0; i < 17; ++i) args[i] = (double)(i + 1);
    toad_script_module_options_init(&options);
    check_equal(toad_script_result_create(ctx, &result), TOAD_SCRIPT_STATUS_OK);
    check_equal(compile_text(ctx, result, source, &options, &module), TOAD_SCRIPT_STATUS_OK);
    check_equal(ts_host_module_execute_numeric(module, 0, 0, args, 16, &output),
                TOAD_SCRIPT_STATUS_OK);
    check_equal(output, 136.0);
    check_equal(ts_host_module_execute_numeric(module, 0, 1, args, 16, &output),
                TOAD_SCRIPT_STATUS_OK);
    check_equal(output, 136.0);
    for (int jit = 0; jit <= 1; ++jit) {
      output = 99;
      check_equal(ts_host_module_execute_numeric(module, 0, jit, args, 17, &output),
                  TOAD_SCRIPT_STATUS_INVALID_ARGUMENT);
      check_equal(output, 99.0);
    }
    destroy_fixture(ctx, result, module);
  }

  it("executes registered host callback by frozen slot in both modes") {
    size_t callback_count = 0;
    toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
    toad_script_result_t *result = NULL;
    toad_script_module_t *module = NULL;
    toad_script_module_options_t options;
    toad_script_host_function_descriptor_t descriptor = {
        .struct_size = sizeof(descriptor), .min_arity = 1, .max_arity = 1,
        .name = {"host_count", 10}};
    double arg = 7;
    double output = 0;
    check_equal(toad_script_result_create(ctx, &result), TOAD_SCRIPT_STATUS_OK);
    check_equal(toad_script_context_register_host_function(
                    ctx, &descriptor, noop_host, &callback_count, result),
                TOAD_SCRIPT_STATUS_OK);
    toad_script_module_options_init(&options);
    check_equal(compile_text(ctx, result,
                             "function f(){return host_count();};export(\"f\");",
                             &options, &module),
                TOAD_SCRIPT_STATUS_UNSUPPORTED_BACKEND_SEMANTIC);
    check_null(module);
    check_equal(compile_text(ctx, result,
                             "function f(a){return host_count(a);};export(\"f\");",
                             &options, &module), TOAD_SCRIPT_STATUS_OK);
    descriptor.name = (toad_script_string_view_t){"host_after_freeze", 17};
    check_equal(toad_script_context_register_host_function(
                    ctx, &descriptor, noop_host, &callback_count, result),
                TOAD_SCRIPT_STATUS_INVALID_STATE);
    check_equal(ts_host_module_execute_numeric(module, 0, 0, &arg, 1, &output),
                TOAD_SCRIPT_STATUS_OK);
    check_equal(output, 1.0);
    check_equal(ts_host_module_execute_numeric(module, 0, 1, &arg, 1, &output),
                TOAD_SCRIPT_STATUS_OK);
    check_equal(output, 1.0);
    check_equal(callback_count, (size_t)2);
    destroy_fixture(ctx, result, module);
  }

  it("uses the parent registry slot with a distinct bare runtime") {
    size_t callback_count = 0;
    size_t decoy_count = 0;
    toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
    toad_script_result_t *result = NULL;
    toad_script_module_t *module = NULL;
    toad_script_module_options_t options;
    toad_script_host_function_descriptor_t descriptor = {
        .struct_size = sizeof(descriptor), .min_arity = 1, .max_arity = 1,
        .name = {"host_count", 10}};
    double arg = 7;
    double output = 0;
    check_equal(toad_script_result_create(ctx, &result), TOAD_SCRIPT_STATUS_OK);
    descriptor.name = (toad_script_string_view_t){"host_decoy", 10};
    check_equal(toad_script_context_register_host_function(
                    ctx, &descriptor, noop_host, &decoy_count, result),
                TOAD_SCRIPT_STATUS_OK);
    descriptor.name = (toad_script_string_view_t){"host_count", 10};
    check_equal(toad_script_context_register_host_function(
                    ctx, &descriptor, echo_numeric_host, &callback_count, result),
                TOAD_SCRIPT_STATUS_OK);
    toad_script_module_options_init(&options);
    check_equal(compile_text(ctx, result,
                             "function f(a){return host_count(a);};export(\"f\");",
                             &options, &module), TOAD_SCRIPT_STATUS_OK);
    for (int jit = 0; jit <= 1; ++jit) {
      toad_script_ctx_t runtime = {0};
      toad_env_init(&runtime.env);
      output = 0;
      check_equal(ts_host_module_execute_numeric_with_runtime(
                      module, &runtime, 0, jit, &arg, 1, &output),
                  TOAD_SCRIPT_STATUS_OK);
      check_equal(output, 7.0);
      check_equal(runtime.env.flow, toad_FLOW_NORMAL);
      check_equal(ctx->env.flow, toad_FLOW_NORMAL);
      toad_env_free(&runtime.env);
    }
    check_equal(callback_count, (size_t)2);
    check_equal(decoy_count, (size_t)0);
    destroy_fixture(ctx, result, module);
  }

  it("publishes callback failure only in the distinct runtime environment") {
    size_t callback_count = 0;
    toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
    toad_script_result_t *result = NULL;
    toad_script_module_t *module = NULL;
    toad_script_module_options_t options;
    toad_script_host_function_descriptor_t descriptor = {
        .struct_size = sizeof(descriptor), .min_arity = 1, .max_arity = 1,
        .name = {"host_fail", 9}};
    double arg = 7;
    check_equal(toad_script_result_create(ctx, &result), TOAD_SCRIPT_STATUS_OK);
    check_equal(toad_script_context_register_host_function(
                    ctx, &descriptor, error_host, &callback_count, result),
                TOAD_SCRIPT_STATUS_OK);
    toad_script_module_options_init(&options);
    check_equal(compile_text(ctx, result,
                             "function f(a){return host_fail(a);};export(\"f\");",
                             &options, &module), TOAD_SCRIPT_STATUS_OK);
    ctx->env.flow = toad_FLOW_NORMAL;
    ctx->env.error_msg[0] = '\0';
    for (int jit = 0; jit <= 1; ++jit) {
      toad_script_ctx_t runtime = {0};
      double output = 99;
      toad_env_init(&runtime.env);
      check_equal(ts_host_module_execute_numeric_with_runtime(
                      module, &runtime, 0, jit, &arg, 1, &output),
                  TOAD_SCRIPT_STATUS_RUNTIME_ERROR);
      check_equal(output, 99.0);
      check_equal(runtime.env.flow, toad_FLOW_THROW);
      check_not_null(strstr(runtime.env.error_msg, "host_fail"));
      check_equal(ctx->env.flow, toad_FLOW_NORMAL);
      check_equal(ctx->env.error_msg[0], '\0');
      toad_env_free(&runtime.env);
    }
    check_equal(callback_count, (size_t)2);
    destroy_fixture(ctx, result, module);
  }

  it("executes initializer in both modes without invoking export metadata") {
    toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
    toad_script_result_t *result = NULL;
    toad_script_module_t *module = NULL;
    toad_script_module_options_t options;
    toad_script_module_options_init(&options);
    check_equal(toad_script_result_create(ctx, &result), TOAD_SCRIPT_STATUS_OK);
    check_equal(compile_text(ctx, result,
                             "function f(){return 1;};export(\"f\");",
                             &options, &module), TOAD_SCRIPT_STATUS_OK);
    check_equal(ts_host_module_execute_initializer(module, 0), TOAD_SCRIPT_STATUS_OK);
    check_equal(ts_host_module_execute_initializer(module, 1), TOAD_SCRIPT_STATUS_OK);
    destroy_fixture(ctx, result, module);
  }

  it("maps deterministic parser allocation failure to out of memory") {
    toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
    toad_script_result_t *result = NULL;
    toad_script_module_t *module = NULL;
    toad_script_module_options_t options;
    toad_script_error_info_t error = {.struct_size = sizeof(error)};
    toad_script_status_t status;
    toad_script_module_options_init(&options);
    check_equal(toad_script_result_create(ctx, &result), TOAD_SCRIPT_STATUS_OK);
    status = ts_host_module_compile_test_parse_oom(
        ctx, (toad_script_string_view_t){"a=1;", 4}, &options, result, &module);
    check_equal(status, TOAD_SCRIPT_STATUS_OUT_OF_MEMORY);
    check_null(module);
    check_equal(toad_script_result_get_error(result, &error), TOAD_SCRIPT_STATUS_OK);
    check_equal(error.status, TOAD_SCRIPT_STATUS_OUT_OF_MEMORY);
    destroy_fixture(ctx, result, NULL);
  }

  it("charges an owned recursive shape once per copied path and stops at its back edge") {
    toad_node_t *root = toad_parse("type Link={v:number,next?:Link};let n:Link={v:1};", 0);
    check_not_null(root);
    char error[256];
    check_equal(toad_validate(root, NULL, error, sizeof(error)), 0);
    toad_node_t value = {.type = TOAD_NODE_NULL, .annotation = root->data.block.statements[1]->annotation};
    check_not_null(value.annotation);
    toad_script_module_options_t options;
    toad_script_module_options_init(&options);
    /* One expression and two records, each with two fields. */
    options.max_ast_nodes = 6;
    check_equal(ts_host_module_test_ast_usage(&value, &options),
                TOAD_SCRIPT_STATUS_LIMIT_EXCEEDED);
    options.max_ast_nodes = 7;
    check_equal(ts_host_module_test_ast_usage(&value, &options), TOAD_SCRIPT_STATUS_OK);
    toad_free(root);
  }

  it("counts class generator yield and template nodes at exact boundaries") {
    toad_node_t text = {.type = TOAD_NODE_TEMPLATE_STRING};
    toad_node_t yielded = {.type = TOAD_NODE_YIELD};
    toad_node_t generator = {.type = TOAD_NODE_GENERATOR_FUNCTION};
    toad_node_t method = {.type = TOAD_NODE_METHOD};
    toad_node_t *methods[1] = {&method};
    toad_node_t klass = {.type = TOAD_NODE_CLASS_DEF};
    toad_script_module_options_t options;
    text.data.template_string.template_str = "four";
    text.data.template_string.len = 4;
    yielded.data.yield_expr.value = &text;
    generator.data.generator_def.body = &yielded;
    method.data.method.body = &generator;
    klass.data.class_def.methods = methods;
    klass.data.class_def.method_count = 1;
    toad_script_module_options_init(&options);
    options.max_ast_nodes = 4;
    check_equal(ts_host_module_test_ast_usage(&klass, &options),
                TOAD_SCRIPT_STATUS_LIMIT_EXCEEDED);
    options.max_ast_nodes = 5;
    options.max_string_bytes = 3;
    check_equal(ts_host_module_test_ast_usage(&klass, &options),
                TOAD_SCRIPT_STATUS_LIMIT_EXCEEDED);
    options.max_string_bytes = 4;
    check_equal(ts_host_module_test_ast_usage(&klass, &options),
                TOAD_SCRIPT_STATUS_OK);
  }
}
