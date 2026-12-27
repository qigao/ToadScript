/**
 * @file test_http_async.c
 * @brief End-to-end tests for Toad non-blocking async HTTP (http.fetch /
 *        http.get_async / http.post_async) backed by CHttp async client
 *        against a real local loopback chttp_application server.
 */
#include "tinytest.h"

#include <chttp_app/app.h>
#include <cmeta/component.h>
#include <cmeta/data_reflect.h>
#include <cmeta/object.h>
#include <core/clock.h>
#include <threads/threads.h>
#include <toad/script.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ============================================================================
 * Local loopback chttp_application test server
 * ============================================================================ */

typedef struct {
  int unused;
} test_http_api_t;

cmeta_reflect_data(test_http_api_t, "toad.test.HttpApi",
                   cmeta_field(int, unused));

cmeta_component_empty(test_http_api);

static cmeta_status SALTS_CONFIGURATOR_CALL test_http_api_create(
    void *provider_context, const cmeta_data_desc *config_data,
    const void *config_value,
    const salts_configurator_dependency *dependencies, size_t dependency_count,
    cmeta_object_ref *out_instance) {
  (void)config_data;
  (void)config_value;
  (void)dependencies;
  (void)dependency_count;
  return cmeta_object_borrow(out_instance, provider_context,
                             cmeta_reflected_data(test_http_api_t), NULL);
}

static int action_json(void *self, const chttp_invocation *inv) {
  (void)self;
  static const char body[] = "{\"ok\":true,\"n\":42,\"msg\":\"hello\"}";
  int rc = chttp_invocation_set_header(inv, "X-Server", "chttp-test");
  if (rc != SALTS_OK) return rc;
  return chttp_invocation_respond(inv, 200u, "application/json", body,
                                  sizeof(body) - 1u);
}

static int action_echo(void *self, const chttp_invocation *inv) {
  (void)self;
  const chttp_server_request_view *req = chttp_invocation_request(inv);
  if (!req) return SALTS_EINVAL;
  const char *auth = chttp_server_request_header(req, "Authorization");
  const char *custom = chttp_server_request_header(req, "X-Custom");
  char body_buf[512];
  size_t copy_len = req->body_size < sizeof(body_buf) - 1u
                        ? req->body_size
                        : sizeof(body_buf) - 1u;
  if (req->body && copy_len > 0u) {
    memcpy(body_buf, req->body, copy_len);
  }
  body_buf[copy_len] = '\0';

  char resp[1024];
  int n = snprintf(
      resp, sizeof(resp),
      "{\"method\":\"POST\",\"auth\":\"%s\",\"custom\":\"%s\",\"body\":\"%s\"}",
      auth ? auth : "", custom ? custom : "", body_buf);
  if (n < 0 || (size_t)n >= sizeof(resp)) return SALTS_EMSGSIZE;
  return chttp_invocation_respond(inv, 200u, "application/json", resp,
                                  (size_t)n);
}

static int action_slow(void *self, const chttp_invocation *inv) {
  (void)self;
  const chttp_server_request_view *req = chttp_invocation_request(inv);
  if (!req) return SALTS_EINVAL;
  const char *id = chttp_server_request_param(req, "id");
  sleep_ms(120);
  char resp[128];
  int n = snprintf(resp, sizeof(resp), "{\"id\":%d,\"proto\":\"%u.%u\"}",
                   id ? atoi(id) : 0, req->http_major, req->http_minor);
  if (n < 0 || (size_t)n >= sizeof(resp)) return SALTS_EMSGSIZE;
  return chttp_invocation_respond(inv, 200u, "application/json", resp,
                                  (size_t)n);
}

static int action_404(void *self, const chttp_invocation *inv) {
  (void)self;
  static const char body[] = "not found";
  return chttp_invocation_respond(inv, 404u, "text/plain", body,
                                  sizeof(body) - 1u);
}

CHTTP_ACTION(action_json);
CHTTP_ACTION(action_echo);
CHTTP_ACTION(action_slow);
CHTTP_ACTION(action_404);

typedef struct {
  test_http_api_t bean;
  salts_configurator_provider_binding provider;
  salts_configurator_deployment deployment;
  chttp_action actions[4];
  chttp_controller controller;
  chttp_application app;
  uint16_t port;
} test_server_fixture_t;

static int test_server_start(test_server_fixture_t *fx) {
  memset(fx, 0, sizeof(*fx));
  fx->provider.struct_size = sizeof(fx->provider);
  fx->provider.abi_version = SALTS_CONFIGURATOR_PROVIDER_BINDING_ABI_VERSION;
  fx->provider.component = cmeta_component_meta(test_http_api);
  fx->provider.provider_context = &fx->bean;
  fx->provider.create = test_http_api_create;

  fx->deployment.provider = &fx->provider;

  fx->actions[0] = (chttp_action)CHTTP_GET("/json", action_json);
  fx->actions[1] = (chttp_action)CHTTP_POST("/echo", action_echo);
  fx->actions[2] = (chttp_action)CHTTP_GET("/slow/:id", action_slow);
  fx->actions[3] = (chttp_action)CHTTP_GET("/status/404", action_404);

  fx->controller.component_id = "test_http_api";
  fx->controller.receiver = cmeta_reflected_data(test_http_api_t);
  fx->controller.actions = fx->actions;
  fx->controller.action_count = 4u;

  chttp_application_config cfg = chttp_application_config_default();
  cfg.http.host = "127.0.0.1";
  cfg.http.port = 0u;
  cfg.http.enable_http2 = 1;
  cfg.http.network.connection_capacity = 32u;
  cfg.workers.workers = 8u;
  cfg.workers.capacity = 32u;
  cfg.components = &fx->deployment;
  cfg.component_count = 1u;
  cfg.controllers = &fx->controller;
  cfg.controller_count = 1u;

  int rc = chttp_application_init(&fx->app, &cfg);
  if (rc != SALTS_OK) return rc;
  rc = chttp_application_start(&fx->app);
  if (rc != SALTS_OK) {
    chttp_application_close(&fx->app, 5000u);
    return rc;
  }
  rc = chttp_application_port(&fx->app, &fx->port);
  if (rc != SALTS_OK || fx->port == 0u) {
    chttp_application_close(&fx->app, 5000u);
    return rc != SALTS_OK ? rc : SALTS_EIO;
  }
  return SALTS_OK;
}

static void test_server_stop(test_server_fixture_t *fx) {
  if (fx && fx->app.impl) {
    (void)chttp_application_close(&fx->app, 5000u);
  }
}

static toad_script_ctx_t *make_net_script_ctx(uint16_t port) {
  toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_BARE);
  if (!ctx) return NULL;
  if (toad_script_load_plugin(ctx, "net") != 0) {
    toad_script_free(ctx);
    return NULL;
  }
  char base_url[64];
  snprintf(base_url, sizeof(base_url), "http://127.0.0.1:%u", (unsigned)port);
  toad_script_bind_str(ctx, "BASE_URL", base_url);
  return ctx;
}

/* ============================================================================
 * E2E Tests
 * ============================================================================ */

spec("http_async") {
  static test_server_fixture_t server;

  before_all() {
    check_equal(test_server_start(&server), SALTS_OK);
    check_true(server.port > 0u);
  }

  after_all() {
    test_server_stop(&server);
  }

  describe("http.fetch single request") {
    it("decodes status, headers, body, and JSON data") {
      toad_script_ctx_t *ctx = make_net_script_ctx(server.port);
      check_not_null(ctx);
      if (!ctx) return;

      int rc = toad_script_run(
          ctx,
          "let res = await http.fetch(BASE_URL + '/json');"
          "status = res.status;"
          "ok = res.data.ok;"
          "n = res.data.n;"
          "msg = res.data.msg;"
          "srv = res.headers['x-server'];"
          "body = res.body;");
      check_equal(rc, 0);
      check_equal(toad_script_get_num(ctx, "status"), 200.0);
      check_equal(toad_script_get_num(ctx, "ok"), 1.0);
      check_equal(toad_script_get_num(ctx, "n"), 42.0);
      check_equal(toad_script_get_str(ctx, "msg"), "hello");
      check_equal(toad_script_get_str(ctx, "srv"), "chttp-test");
      check_contains(toad_script_get_str(ctx, "body"), "\"n\":42");

      toad_script_free(ctx);
    }

    it("supports POST, custom headers, bearer_token, get_async, post_async, and non-2xx") {
      toad_script_ctx_t *ctx = make_net_script_ctx(server.port);
      check_not_null(ctx);
      if (!ctx) return;

      int rc = toad_script_run(
          ctx,
          "let r1 = await http.fetch(BASE_URL + '/echo', {"
          "  method: 'POST',"
          "  body: 'hello-fetch',"
          "  bearer_token: 'tok-123',"
          "  headers: { 'X-Custom': 'val-1' }"
          "});"
          "r1_status = r1.status;"
          "r1_auth = r1.data.auth;"
          "r1_custom = r1.data.custom;"
          "r1_body = r1.data.body;"
          "let r2 = await http.post_async(BASE_URL + '/echo', 'hello-post', {"
          "  headers: { 'X-Custom': 'val-2' }"
          "});"
          "r2_status = r2.status;"
          "r2_custom = r2.data.custom;"
          "r2_body = r2.data.body;"
          "let r3 = await http.get_async(BASE_URL + '/status/404');"
          "r3_status = r3.status;"
          "r3_body = r3.body;");
      check_equal(rc, 0);
      check_equal(toad_script_get_num(ctx, "r1_status"), 200.0);
      check_equal(toad_script_get_str(ctx, "r1_auth"), "Bearer tok-123");
      check_equal(toad_script_get_str(ctx, "r1_custom"), "val-1");
      check_equal(toad_script_get_str(ctx, "r1_body"), "hello-fetch");
      check_equal(toad_script_get_num(ctx, "r2_status"), 200.0);
      check_equal(toad_script_get_str(ctx, "r2_custom"), "val-2");
      check_equal(toad_script_get_str(ctx, "r2_body"), "hello-post");
      check_equal(toad_script_get_num(ctx, "r3_status"), 404.0);
      check_equal(toad_script_get_str(ctx, "r3_body"), "not found");

      toad_script_free(ctx);
    }
  }

  describe("Promise.all true concurrency") {
    it("executes 6 concurrent 120ms requests in parallel") {
      toad_script_ctx_t *ctx = make_net_script_ctx(server.port);
      check_not_null(ctx);
      if (!ctx) return;

      /* Warm up connection/driver lazily before timing */
      check_equal(
          toad_script_run(ctx, "let _w = await http.fetch(BASE_URL + '/json');"),
          0);

      uint64_t t0 = monotonic_ms();
      int rc = toad_script_run(
          ctx,
          "let results = await Promise.all(["
          "  http.fetch(BASE_URL + '/slow/1'),"
          "  http.fetch(BASE_URL + '/slow/2'),"
          "  http.fetch(BASE_URL + '/slow/3'),"
          "  http.fetch(BASE_URL + '/slow/4'),"
          "  http.fetch(BASE_URL + '/slow/5'),"
          "  http.fetch(BASE_URL + '/slow/6')"
          "]);"
          "sum = 0;"
          "ok_count = 0;"
          "for (let i = 0; i < results.length; i++) {"
          "  if (results[i].status == 200) ok_count += 1;"
          "  sum += results[i].data.id * (i + 1);"
          "}");
      uint64_t elapsed = monotonic_ms() - t0;

      check_equal(rc, 0);
      check_equal(toad_script_get_num(ctx, "ok_count"), 6.0);
      /* 1*1 + 2*2 + 3*3 + 4*4 + 5*5 + 6*6 = 91 proves order preservation too */
      check_equal(toad_script_get_num(ctx, "sum"), 91.0);
      /* Sequential would be >= 720ms; parallel should finish in ~120-250ms. */
      check_true(elapsed < 550u);

      toad_script_free(ctx);
    }

    it("supports HTTP/2 multiplexed concurrency with transport='h2'") {
      toad_script_ctx_t *ctx = make_net_script_ctx(server.port);
      check_not_null(ctx);
      if (!ctx) return;

      /* Warm up driver and HTTP/2 connection before timing multiplexed streams */
      check_equal(
          toad_script_run(ctx, "let _w = await http.fetch(BASE_URL + '/json', { transport: 'h2' });"),
          0);

      uint64_t t0 = monotonic_ms();
      int rc = toad_script_run(
          ctx,
          "let results = await Promise.all(["
          "  http.fetch(BASE_URL + '/slow/1', { transport: 'h2' }),"
          "  http.fetch(BASE_URL + '/slow/2', { transport: 'h2' }),"
          "  http.fetch(BASE_URL + '/slow/3', { transport: 'h2' }),"
          "  http.fetch(BASE_URL + '/slow/4', { transport: 'h2' })"
          "]);"
          "h2_ok = 0;"
          "h2_sum = 0;"
          "h2_proto = results[0].data.proto;"
          "for (let i = 0; i < results.length; i++) {"
          "  if (results[i].status == 200) h2_ok += 1;"
          "  h2_sum += results[i].data.id;"
          "}");
      uint64_t elapsed = monotonic_ms() - t0;

      check_equal(rc, 0);
      check_equal(toad_script_get_num(ctx, "h2_ok"), 4.0);
      check_equal(toad_script_get_num(ctx, "h2_sum"), 10.0);
      check_equal(toad_script_get_str(ctx, "h2_proto"), "2.0");
      check_true(elapsed < 400u);

      toad_script_free(ctx);
    }
  }

  describe("Errors, timeouts, cancellation, and teardown") {
    it("rejects on request timeout and invalid URL") {
      toad_script_ctx_t *ctx = make_net_script_ctx(server.port);
      check_not_null(ctx);
      if (!ctx) return;

      int rc = toad_script_run(
          ctx,
          "timeout_caught = 0;"
          "try {"
          "  await http.fetch(BASE_URL + '/slow/9', { timeout: 30 });"
          "} catch (e) {"
          "  timeout_caught = 1;"
          "  timeout_err = e;"
          "}"
          "bad_url_caught = 0;"
          "try {"
          "  await http.fetch('not-a-valid-url');"
          "} catch (e) {"
          "  bad_url_caught = 1;"
          "  bad_url_err = e;"
          "}");
      check_equal(rc, 0);
      check_equal(toad_script_get_num(ctx, "timeout_caught"), 1.0);
      check_true(toad_script_get_str(ctx, "timeout_err") != NULL &&
                 strlen(toad_script_get_str(ctx, "timeout_err")) > 0u);
      check_equal(toad_script_get_num(ctx, "bad_url_caught"), 1.0);
      check_contains(toad_script_get_str(ctx, "bad_url_err"), "URL");

      toad_script_free(ctx);
    }

    it("cancels in-flight fetch via task.cancel and shuts down mid-flight cleanly") {
      toad_script_ctx_t *ctx = make_net_script_ctx(server.port);
      check_not_null(ctx);
      if (!ctx) return;

      int rc = toad_script_run(
          ctx,
          "let p = http.fetch(BASE_URL + '/slow/10');"
          "cancel_ok = task.cancel(p);"
          "cancel_caught = 0;"
          "try { await p; } catch (e) { cancel_caught = 1; }");
      check_equal(rc, 0);
      check_equal(toad_script_get_num(ctx, "cancel_ok"), 1.0);
      check_equal(toad_script_get_num(ctx, "cancel_caught"), 1.0);

      /* Fire unawaited in-flight fetches and immediately tear down script ctx */
      rc = toad_script_run(
          ctx,
          "let d1 = http.fetch(BASE_URL + '/slow/11');"
          "let d2 = http.fetch(BASE_URL + '/slow/12');"
          "let d3 = http.fetch(BASE_URL + '/slow/13');");
      check_equal(rc, 0);
      toad_script_free(ctx);
    }
  }
}
