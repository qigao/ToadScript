/**
 * @file test_http_server.c
 * @brief End-to-end tests for Toad async HTTP server (http.serve / http.close)
 *        including async handlers, nested http.fetch proxy, Promise.all
 *        concurrency, HTTP/2, error propagation, and mid-flight teardown.
 */
#include "tinytest.h"

#include <core/clock.h>
#include <toad/script.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#include <direct.h>
#include <process.h>
#define test_mkdir(p) _mkdir(p)
#define test_rmdir(p) _rmdir(p)
#define test_getpid() _getpid()
#else
#include <sys/stat.h>
#include <unistd.h>
#define test_mkdir(p) mkdir((p), 0700)
#define test_rmdir(p) rmdir(p)
#define test_getpid() getpid()
#endif

static toad_script_ctx_t *make_net_ctx(void) {
  toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_BARE);
  if (!ctx) return NULL;
  if (toad_script_load_plugin(ctx, "net") != 0) {
    toad_script_free(ctx);
    return NULL;
  }
  return ctx;
}

spec("http_server") {
  describe("Sync & async routes, params, query, headers, JSON") {
    it("serves GET/POST/DELETE routes with params, query, headers, and JSON") {
      toad_script_ctx_t *ctx = make_net_ctx();
      check_not_null(ctx);
      if (!ctx) return;

      int rc = toad_script_run(
          ctx,
          "let srv = http.serve({"
          "  host: '127.0.0.1',"
          "  port: 0,"
          "  routes: ["
          "    { method: 'GET', path: '/ping', handler: (req) => 'pong' },"
          "    { method: 'GET', path: '/users/:id', handler: async (req) => {"
          "        await task.sleep(10);"
          "        return {"
          "          status: 200,"
          "          headers: { 'X-Toad': 'async-v1' },"
          "          json: { id: req.params.id, query: req.query, client: req.headers['x-client'] }"
          "        };"
          "      }"
          "    },"
          "    { method: 'POST', path: '/echo', handler: async (req) => {"
          "        await task.yield();"
          "        return {"
          "          status: 201,"
          "          json: { got: req.data.name, count: req.data.items.length }"
          "        };"
          "      }"
          "    },"
          "    { method: 'DELETE', path: '/empty', handler: (req) => null }"
          "  ]"
          "});"
          "srv_port = srv.port;"
          "let r_ping = await http.fetch(srv.url + '/ping');"
          "ping_status = r_ping.status;"
          "ping_body = r_ping.body;"
          "let r_user = await http.fetch(srv.url + '/users/42?verbose=1', {"
          "  headers: { 'X-Client': 'toad-test' }"
          "});"
          "user_status = r_user.status;"
          "user_hdr = r_user.headers['x-toad'];"
          "user_id = r_user.data.id;"
          "user_q = r_user.data.query;"
          "user_cli = r_user.data.client;"
          "let r_post = await http.fetch(srv.url + '/echo', {"
          "  method: 'POST',"
          "  headers: { 'Content-Type': 'application/json' },"
          "  body: '{\"name\":\"alice\",\"items\":[1,2,3]}'"
          "});"
          "post_status = r_post.status;"
          "post_got = r_post.data.got;"
          "post_cnt = r_post.data.count;"
          "let r_del = await http.fetch(srv.url + '/empty', { method: 'DELETE' });"
          "del_status = r_del.status;"
          "let r_404 = await http.fetch(srv.url + '/missing');"
          "nf_status = r_404.status;"
          "closed1 = http.close(srv) ? 1 : 0;"
          "closed2 = http.close(srv) ? 1 : 0;");

      check_equal(rc, 0);
      check_true(toad_script_get_num(ctx, "srv_port") > 0.0);
      check_equal(toad_script_get_num(ctx, "ping_status"), 200.0);
      check_equal(toad_script_get_str(ctx, "ping_body"), "pong");
      check_equal(toad_script_get_num(ctx, "user_status"), 200.0);
      check_equal(toad_script_get_str(ctx, "user_hdr"), "async-v1");
      check_equal(toad_script_get_str(ctx, "user_id"), "42");
      check_equal(toad_script_get_str(ctx, "user_q"), "verbose=1");
      check_equal(toad_script_get_str(ctx, "user_cli"), "toad-test");
      check_equal(toad_script_get_num(ctx, "post_status"), 201.0);
      check_equal(toad_script_get_str(ctx, "post_got"), "alice");
      check_equal(toad_script_get_num(ctx, "post_cnt"), 3.0);
      check_equal(toad_script_get_num(ctx, "del_status"), 204.0);
      check_equal((int)toad_script_get_num(ctx, "nf_status"), 404);
      check_equal(toad_script_get_num(ctx, "closed1"), 1.0);
      check_equal(toad_script_get_num(ctx, "closed2"), 0.0);

      toad_script_free(ctx);
    }
  }

  describe("Async gateway proxy and concurrency") {
    it("allows async server handlers to fan out concurrent http.fetch calls to an upstream Toad server") {
      toad_script_ctx_t *ctx = make_net_ctx();
      check_not_null(ctx);
      if (!ctx) return;

      check_equal(
          toad_script_run(
              ctx,
              "upstream = http.serve({"
              "  routes: ["
              "    { method: 'GET', path: '/item/:id', handler: async (req) => {"
              "        await task.sleep(80);"
              "        return { json: { id: req.params.id, src: 'up' } };"
              "      }"
              "    }"
              "  ]"
              "});"
              "up_url = upstream.url;"
              "gateway = http.serve({"
              "  routes: ["
              "    { method: 'GET', path: '/agg', handler: async (req) => {"
              "        let parts = await Promise.all(["
              "          http.fetch(up_url + '/item/10'),"
              "          http.fetch(up_url + '/item/20'),"
              "          http.fetch(up_url + '/item/30')"
              "        ]);"
              "        return {"
              "          status: 200,"
              "          json: {"
              "            a: parts[0].data.id,"
              "            b: parts[1].data.id,"
              "            c: parts[2].data.id,"
              "            src: parts[0].data.src"
              "          }"
              "        };"
              "      }"
              "    }"
              "  ]"
              "});"
              "let _warm = await http.fetch(up_url + '/item/0');"),
          0);

      uint64_t t0 = monotonic_ms();
      int rc = toad_script_run(
          ctx,
          "let res = await http.fetch(gateway.url + '/agg');"
          "agg_status = res.status;"
          "agg_a = res.data.a;"
          "agg_b = res.data.b;"
          "agg_c = res.data.c;"
          "agg_src = res.data.src;");
      uint64_t elapsed = monotonic_ms() - t0;

      check_equal(toad_script_run(ctx, "http.close(gateway); http.close(upstream);"), 0);
      check_equal(rc, 0);
      check_equal(toad_script_get_num(ctx, "agg_status"), 200.0);
      check_equal(toad_script_get_str(ctx, "agg_a"), "10");
      check_equal(toad_script_get_str(ctx, "agg_b"), "20");
      check_equal(toad_script_get_str(ctx, "agg_c"), "30");
      check_equal(toad_script_get_str(ctx, "agg_src"), "up");
      /* 3 x 80ms upstream requests run concurrently inside gateway handler. */
      check_true(elapsed < 450u);

      toad_script_free(ctx);
    }

    it("handles 6 concurrent H1 requests and 4 concurrent HTTP/2 requests in parallel") {
      toad_script_ctx_t *ctx = make_net_ctx();
      check_not_null(ctx);
      if (!ctx) return;

      check_equal(
          toad_script_run(
              ctx,
              "srv = http.serve({"
              "  http2: true,"
              "  workers: 8,"
              "  routes: ["
              "    { method: 'GET', path: '/slow/:id', handler: async (req) => {"
              "        await task.sleep(100);"
              "        return { json: { id: req.params.id, ver: req.http_version } };"
              "      }"
              "    }"
              "  ]"
              "});"
              "let _warm = await http.fetch(srv.url + '/slow/0');"),
          0);

      uint64_t t0 = monotonic_ms();
      int rc = toad_script_run(
          ctx,
          "let h1 = await Promise.all(["
          "  http.fetch(srv.url + '/slow/1'),"
          "  http.fetch(srv.url + '/slow/2'),"
          "  http.fetch(srv.url + '/slow/3'),"
          "  http.fetch(srv.url + '/slow/4'),"
          "  http.fetch(srv.url + '/slow/5'),"
          "  http.fetch(srv.url + '/slow/6')"
          "]);"
          "h1_ok = 0;"
          "for (let i = 0; i < h1.length; i++) { if (h1[i].status == 200) h1_ok += 1; }"
          "h1_last = h1[5].data.id;");
      uint64_t h1_elapsed = monotonic_ms() - t0;

      check_equal(rc, 0);
      check_equal(toad_script_get_num(ctx, "h1_ok"), 6.0);
      check_equal(toad_script_get_str(ctx, "h1_last"), "6");
      /* Sequential would be >= 600ms; parallel should finish near 100-250ms. */
      check_true(h1_elapsed < 480u);

      uint64_t t1 = monotonic_ms();
      rc = toad_script_run(
          ctx,
          "let h2 = await Promise.all(["
          "  http.fetch(srv.url + '/slow/1', { transport: 'h2' }),"
          "  http.fetch(srv.url + '/slow/2', { transport: 'h2' }),"
          "  http.fetch(srv.url + '/slow/3', { transport: 'h2' }),"
          "  http.fetch(srv.url + '/slow/4', { transport: 'h2' })"
          "]);"
          "h2_ok = 0;"
          "for (let i = 0; i < h2.length; i++) { if (h2[i].status == 200) h2_ok += 1; }"
          "h2_ver = h2[0].data.ver;");
      uint64_t h2_elapsed = monotonic_ms() - t1;

      check_equal(toad_script_run(ctx, "http.close(srv);"), 0);
      check_equal(rc, 0);
      check_equal(toad_script_get_num(ctx, "h2_ok"), 4.0);
      check_equal(toad_script_get_str(ctx, "h2_ver"), "2.0");
      check_true(h2_elapsed < 350u);

      toad_script_free(ctx);
    }
  }

  describe("Errors and teardown safety") {
    it("turns sync throws and async rejections into 500 responses") {
      toad_script_ctx_t *ctx = make_net_ctx();
      check_not_null(ctx);
      if (!ctx) return;

      int rc = toad_script_run(
          ctx,
          "let srv = http.serve({"
          "  routes: ["
          "    { method: 'GET', path: '/sync-err', handler: (req) => { throw 'sync boom'; } },"
          "    { method: 'GET', path: '/async-err', handler: async (req) => {"
          "        await task.yield();"
          "        throw 'async boom';"
          "      }"
          "    }"
          "  ]"
          "});"
          "let r1 = await http.fetch(srv.url + '/sync-err');"
          "s1 = r1.status; b1 = r1.body;"
          "let r2 = await http.fetch(srv.url + '/async-err');"
          "s2 = r2.status; b2 = r2.body;"
          "http.close(srv);");

      check_equal(rc, 0);
      check_equal(toad_script_get_num(ctx, "s1"), 500.0);
      check_contains(toad_script_get_str(ctx, "b1"), "sync boom");
      check_equal(toad_script_get_num(ctx, "s2"), 500.0);
      check_contains(toad_script_get_str(ctx, "b2"), "async boom");

      toad_script_free(ctx);
    }

    it("tears down cleanly on toad_script_free without http.close even mid-flight") {
      toad_script_ctx_t *ctx = make_net_ctx();
      check_not_null(ctx);
      if (!ctx) return;

      int rc = toad_script_run(
          ctx,
          "let srv = http.serve({"
          "  routes: ["
          "    { method: 'GET', path: '/hang', handler: async (req) => {"
          "        await task.sleep(2000);"
          "        return 'late';"
          "      }"
          "    }"
          "  ]"
          "});"
          "let p1 = http.fetch(srv.url + '/hang');"
          "let p2 = http.fetch(srv.url + '/hang');"
          "await task.sleep(25);");
      check_equal(rc, 0);

      /* Immediately destroy script ctx with server open and 2 requests in-flight */
      toad_script_free(ctx);
    }
  }

  describe("SSE streaming responses") {
    it("streams batch SSE arrays and live async producer functions") {
      toad_script_ctx_t *ctx = make_net_ctx();
      check_not_null(ctx);
      if (!ctx) return;

      int rc = toad_script_run(
          ctx,
          "let srv = http.serve({"
          "  routes: ["
          "    { method: 'GET', path: '/sse-batch', handler: (req) => ({"
          "        sse: ["
          "          { event: 'start', id: '1', data: 'hello' },"
          "          { event: 'tick', id: '2', json: { n: 42 }, retry: 1500 },"
          "          'tail'"
          "        ]"
          "      })"
          "    },"
          "    { method: 'GET', path: '/sse-live', handler: (req) => {"
          "        let i = 0;"
          "        return {"
          "          sse: async () => {"
          "            if (i >= 3) return null;"
          "            await task.sleep(10);"
          "            i += 1;"
          "            return { event: 'msg', id: '' + i, json: { seq: i } };"
          "          }"
          "        };"
          "      }"
          "    }"
          "  ]"
          "});"
          "let rb = await http.fetch(srv.url + '/sse-batch');"
          "rb_status = rb.status;"
          "rb_ct = rb.headers['content-type'];"
          "rb_cc = rb.headers['cache-control'];"
          "rb_body = rb.body;"
          "let rl1 = await http.fetch(srv.url + '/sse-live');"
          "rl1_status = rl1.status;"
          "rl1_ct = rl1.headers['content-type'];"
          "rl1_body = rl1.body;"
          "let rl2 = await http.fetch(srv.url + '/sse-live');"
          "rl2_status = rl2.status;"
          "rl2_body = rl2.body;"
          "http.close(srv);");

      check_equal(rc, 0);
      check_equal(toad_script_get_num(ctx, "rb_status"), 200.0);
      check_contains(toad_script_get_str(ctx, "rb_ct"), "text/event-stream");
      check_contains(toad_script_get_str(ctx, "rb_cc"), "no-cache");
      check_contains(toad_script_get_str(ctx, "rb_body"), "event: start\n");
      check_contains(toad_script_get_str(ctx, "rb_body"), "id: 1\n");
      check_contains(toad_script_get_str(ctx, "rb_body"), "data: hello\n\n");
      check_contains(toad_script_get_str(ctx, "rb_body"), "data: {\"n\":42}\n");
      check_contains(toad_script_get_str(ctx, "rb_body"), "retry: 1500\n");
      check_contains(toad_script_get_str(ctx, "rb_body"), "data: tail\n\n");

      check_equal(toad_script_get_num(ctx, "rl1_status"), 200.0);
      check_contains(toad_script_get_str(ctx, "rl1_ct"), "text/event-stream");
      check_contains(toad_script_get_str(ctx, "rl1_body"), "data: {\"seq\":1}\n");
      check_contains(toad_script_get_str(ctx, "rl1_body"), "data: {\"seq\":2}\n");
      check_contains(toad_script_get_str(ctx, "rl1_body"), "data: {\"seq\":3}\n");

      check_equal(toad_script_get_num(ctx, "rl2_status"), 200.0);
      check_contains(toad_script_get_str(ctx, "rl2_body"), "data: {\"seq\":3}\n");

      toad_script_free(ctx);
    }

    it("cleans up mid-flight async SSE producer on toad_script_free without deadlock") {
      toad_script_ctx_t *ctx = make_net_ctx();
      check_not_null(ctx);
      if (!ctx) return;

      int rc = toad_script_run(
          ctx,
          "let srv = http.serve({"
          "  routes: ["
          "    { method: 'GET', path: '/sse-slow', handler: (req) => ({"
          "        sse: async () => {"
          "          await task.sleep(2000);"
          "          return { data: 'never' };"
          "        }"
          "      })"
          "    }"
          "  ]"
          "});"
          "let p = http.fetch(srv.url + '/sse-slow');"
          "await task.sleep(25);");
      check_equal(rc, 0);
      toad_script_free(ctx);
    }
  }

  describe("Static file serving, assets mount, and CORS") {
    it("serves per-route files with Range, ETag/304, and 404, plus static assets mount") {
      char dir_path[256];
      char file_path[320];
      char missing_path[320];
      const char *tmp = getenv("TEMP");
      if (!tmp || !tmp[0]) tmp = getenv("TMPDIR");
      if (!tmp || !tmp[0]) tmp = "/tmp";
      snprintf(dir_path, sizeof(dir_path), "%s/toad_http_srv_%d", tmp, (int)test_getpid());
      (void)test_mkdir(dir_path);
      snprintf(file_path, sizeof(file_path), "%s/sample.txt", dir_path);
      snprintf(missing_path, sizeof(missing_path), "%s/nope.txt", dir_path);

      FILE *fp = fopen(file_path, "wb");
      check_not_null(fp);
      if (!fp) return;
      static const char content[] = "hello world 0123456789";
      fwrite(content, 1u, sizeof(content) - 1u, fp);
      fclose(fp);

      toad_script_ctx_t *ctx = make_net_ctx();
      check_not_null(ctx);
      if (!ctx) {
        remove(file_path);
        (void)test_rmdir(dir_path);
        return;
      }

      toad_script_bind_str(ctx, "ASSET_DIR", dir_path);
      toad_script_bind_str(ctx, "FILE_PATH", file_path);
      toad_script_bind_str(ctx, "MISSING_PATH", missing_path);

      int rc = toad_script_run(
          ctx,
          "let srv = http.serve({"
          "  assets: {"
          "    prefix: '/static',"
          "    root: ASSET_DIR,"
          "    cache_control: 'public, max-age=60'"
          "  },"
          "  routes: ["
          "    { method: 'GET', path: '/dl', handler: (req) => ({"
          "        file: FILE_PATH,"
          "        content_type: 'text/plain',"
          "        etag: '\"v1\"'"
          "      })"
          "    },"
          "    { method: 'GET', path: '/dl-missing', handler: (req) => ({ file: MISSING_PATH }) }"
          "  ]"
          "});"
          "let r_full = await http.fetch(srv.url + '/dl');"
          "f_status = r_full.status;"
          "f_body = r_full.body;"
          "f_etag = r_full.headers['etag'];"
          "let r_range = await http.fetch(srv.url + '/dl', { headers: { 'Range': 'bytes=0-4' } });"
          "r_status = r_range.status;"
          "r_body = r_range.body;"
          "let r_304 = await http.fetch(srv.url + '/dl', { headers: { 'If-None-Match': '\"v1\"' } });"
          "c_status = r_304.status;"
          "let r_nf = await http.fetch(srv.url + '/dl-missing');"
          "nf_status = r_nf.status;"
          "let r_asset = await http.fetch(srv.url + '/static/sample.txt');"
          "a_status = r_asset.status;"
          "a_body = r_asset.body;"
          "a_cc = r_asset.headers['cache-control'];"
          "let r_asset_nf = await http.fetch(srv.url + '/static/nope.txt');"
          "anf_status = r_asset_nf.status;"
          "http.close(srv);");

      check_equal(rc, 0);
      check_equal(toad_script_get_num(ctx, "f_status"), 200.0);
      check_equal(toad_script_get_str(ctx, "f_body"), "hello world 0123456789");
      check_equal(toad_script_get_str(ctx, "f_etag"), "\"v1\"");
      check_equal(toad_script_get_num(ctx, "r_status"), 206.0);
      check_equal(toad_script_get_str(ctx, "r_body"), "hello");
      check_equal(toad_script_get_num(ctx, "c_status"), 304.0);
      check_equal((int)toad_script_get_num(ctx, "nf_status"), 404);
      check_equal(toad_script_get_num(ctx, "a_status"), 200.0);
      check_equal(toad_script_get_str(ctx, "a_body"), "hello world 0123456789");
      check_contains(toad_script_get_str(ctx, "a_cc"), "max-age=60");
      check_equal(toad_script_get_num(ctx, "anf_status"), 404.0);

      toad_script_free(ctx);
      remove(file_path);
      (void)test_rmdir(dir_path);
    }

    it("handles CORS preflight OPTIONS and allowed/disallowed origins") {
      toad_script_ctx_t *ctx = make_net_ctx();
      check_not_null(ctx);
      if (!ctx) return;

      int rc = toad_script_run(
          ctx,
          "let srv = http.serve({"
          "  cors: {"
          "    origins: ['https://app.example.com'],"
          "    methods: 'GET,POST',"
          "    allowed_headers: 'Content-Type,X-Custom',"
          "    exposed_headers: 'X-Toad',"
          "    max_age: 600,"
          "    credentials: true"
          "  },"
          "  routes: ["
          "    { method: 'GET', path: '/api', handler: (req) => ({"
          "        status: 200,"
          "        headers: { 'X-Toad': 'ok' },"
          "        json: { ok: true }"
          "      })"
          "    }"
          "  ]"
          "});"
          "let pre = await http.fetch(srv.url + '/api', {"
          "  method: 'OPTIONS',"
          "  headers: {"
          "    'Origin': 'https://app.example.com',"
          "    'Access-Control-Request-Method': 'POST',"
          "    'Access-Control-Request-Headers': 'X-Custom'"
          "  }"
          "});"
          "pre_status = pre.status;"
          "pre_origin = pre.headers['access-control-allow-origin'];"
          "pre_methods = pre.headers['access-control-allow-methods'];"
          "pre_hdrs = pre.headers['access-control-allow-headers'];"
          "pre_age = pre.headers['access-control-max-age'];"
          "pre_cred = pre.headers['access-control-allow-credentials'];"
          "let ok_r = await http.fetch(srv.url + '/api', {"
          "  headers: { 'Origin': 'https://app.example.com' }"
          "});"
          "ok_status = ok_r.status;"
          "ok_origin = ok_r.headers['access-control-allow-origin'];"
          "ok_expose = ok_r.headers['access-control-expose-headers'];"
          "let bad_r = await http.fetch(srv.url + '/api', {"
          "  headers: { 'Origin': 'https://evil.example.com' }"
          "});"
          "bad_has_acao = bad_r.headers['access-control-allow-origin'] ? 1 : 0;"
          "http.close(srv);");

      check_equal(rc, 0);
      check_true(toad_script_get_num(ctx, "pre_status") == 204.0 ||
                 toad_script_get_num(ctx, "pre_status") == 200.0);
      check_equal(toad_script_get_str(ctx, "pre_origin"), "https://app.example.com");
      check_contains(toad_script_get_str(ctx, "pre_methods"), "POST");
      check_contains(toad_script_get_str(ctx, "pre_hdrs"), "X-Custom");
      check_equal(toad_script_get_str(ctx, "pre_age"), "600");
      check_equal(toad_script_get_str(ctx, "pre_cred"), "true");
      check_equal(toad_script_get_num(ctx, "ok_status"), 200.0);
      check_equal(toad_script_get_str(ctx, "ok_origin"), "https://app.example.com");
      check_contains(toad_script_get_str(ctx, "ok_expose"), "X-Toad");
      check_equal(toad_script_get_num(ctx, "bad_has_acao"), 0.0);

      toad_script_free(ctx);
    }
  }

  describe("WebSocket server and async WebSocket client") {
    it("exchanges messages with on_open, async on_message awaiting http.fetch, and on_close") {
      toad_script_ctx_t *ctx = make_net_ctx();
      check_not_null(ctx);
      if (!ctx) return;

      int rc = toad_script_run(
          ctx,
          "closed_count = 0;"
          "closed_code = 0;"
          "let srv = http.serve({"
          "  routes: ["
          "    { method: 'GET', path: '/lookup/:key', handler: async (req) => {"
          "        await task.sleep(10);"
          "        return { json: { val: 'v-' + req.params.key } };"
          "      }"
          "    }"
          "  ],"
          "  websockets: ["
          "    {"
          "      path: '/ws/:room',"
          "      subprotocol: 'chat.v1',"
          "      on_open: (peer) => {"
          "        http.ws_send(srv, peer, 'welcome:' + peer.params.room + ':' + peer.headers['x-user']);"
          "      },"
          "      on_message: async (peer, msg) => {"
          "        if (msg.data == 'fetch:k1') {"
          "          let r = await http.fetch(srv.url + '/lookup/k1');"
          "          http.ws_send(srv, peer, 'looked:' + r.data.val);"
          "        } else {"
          "          http.ws_send(srv, peer, 'echo:' + msg.data);"
          "        }"
          "      },"
          "      on_close: (peer, info) => {"
          "        closed_count += 1;"
          "        closed_code = info.code;"
          "      }"
          "    }"
          "  ]"
          "});"
          "let sock = await ws.open_async(srv.ws_url + '/ws/lobby', {"
          "  subprotocol: 'chat.v1',"
          "  headers: { 'X-User': 'bob' }"
          "});"
          "open_status = sock.status;"
          "let m0 = await ws.recv_async(sock, 3000);"
          "m0_kind = m0.kind; m0_data = m0.data;"
          "let s1 = await ws.send_async(sock, 'hello');"
          "s1_bytes = s1;"
          "let m1 = await ws.recv_async(sock, 3000);"
          "m1_data = m1.data;"
          "await ws.send_async(sock, 'fetch:k1');"
          "let m2 = await ws.recv_async(sock, 3000);"
          "m2_data = m2.data;"
          "let c_ok = await ws.close_async(sock, 1000, 'bye');"
          "close_ok = c_ok ? 1 : 0;"
          "await task.sleep(40);"
          "http.close(srv);");

      if (rc != 0) printf("ws test1 error: %s\n", toad_script_get_error(ctx));
      check_equal(rc, 0);
      check_equal((int)toad_script_get_num(ctx, "open_status"), 101);
      check_equal(toad_script_get_str(ctx, "m0_kind"), "message");
      check_equal(toad_script_get_str(ctx, "m0_data"), "welcome:lobby:bob");
      check_equal((int)toad_script_get_num(ctx, "s1_bytes"), 5);
      check_equal(toad_script_get_str(ctx, "m1_data"), "echo:hello");
      check_equal(toad_script_get_str(ctx, "m2_data"), "looked:v-k1");
      check_equal((int)toad_script_get_num(ctx, "close_ok"), 1);
      check_equal((int)toad_script_get_num(ctx, "closed_count"), 1);
      check_equal((int)toad_script_get_num(ctx, "closed_code"), 1000);

      toad_script_free(ctx);
    }

    it("supports concurrent async WS clients via Promise.all and HTTP/2 RFC 8441") {
      toad_script_ctx_t *ctx = make_net_ctx();
      check_not_null(ctx);
      if (!ctx) return;

      int rc = toad_script_run(
          ctx,
          "let srv = http.serve({"
          "  http2: true,"
          "  websockets: ["
          "    {"
          "      path: '/echo',"
          "      on_message: async (peer, msg) => {"
          "        await task.sleep(15);"
          "        http.ws_send(srv, peer, 're:' + msg.data);"
          "      }"
          "    }"
          "  ]"
          "});"
          "async function roundtrip(url, label, opts) {"
          "  let s = await ws.open_async(url, opts);"
          "  await ws.send_async(s, label);"
          "  let r = await ws.recv_async(s, 3000);"
          "  await ws.close_async(s);"
          "  return r.data;"
          "}"
          "let h1 = await Promise.all(["
          "  roundtrip(srv.ws_url + '/echo', 'c1', null),"
          "  roundtrip(srv.ws_url + '/echo', 'c2', null),"
          "  roundtrip(srv.ws_url + '/echo', 'c3', null)"
          "]);"
          "r1 = h1[0]; r2 = h1[1]; r3 = h1[2];"
          "let h2 = await Promise.all(["
          "  roundtrip(srv.ws_url + '/echo', 'h2a', { transport: 'h2' }),"
          "  roundtrip(srv.ws_url + '/echo', 'h2b', { transport: 'h2' })"
          "]);"
          "h2_1 = h2[0]; h2_2 = h2[1];"
          "http.close(srv);");

      if (rc != 0) printf("ws test2 error: %s\n", toad_script_get_error(ctx));
      check_equal(rc, 0);
      check_equal(toad_script_get_str(ctx, "r1"), "re:c1");
      check_equal(toad_script_get_str(ctx, "r2"), "re:c2");
      check_equal(toad_script_get_str(ctx, "r3"), "re:c3");
      check_equal(toad_script_get_str(ctx, "h2_1"), "re:h2a");
      check_equal(toad_script_get_str(ctx, "h2_2"), "re:h2b");

      toad_script_free(ctx);
    }

    it("handles ws.recv_async timeout, task.cancel, and mid-flight toad_script_free") {
      toad_script_ctx_t *ctx = make_net_ctx();
      check_not_null(ctx);
      if (!ctx) return;

      int rc = toad_script_run(
          ctx,
          "let srv = http.serve({"
          "  websockets: ["
          "    { path: '/quiet', on_message: (peer, msg) => {} }"
          "  ]"
          "});"
          "let s = await ws.open_async(srv.ws_url + '/quiet');"
          "to_caught = 0;"
          "try { await ws.recv_async(s, 35); } catch (e) { to_caught = 1; to_msg = e; }"
          "let pr = ws.recv_async(s, 5000);"
          "c_ok = task.cancel(pr);"
          "c_caught = 0;"
          "try { await pr; } catch (e) { c_caught = 1; }"
          "let dangling = ws.recv_async(s, 5000);");

      if (rc != 0) printf("ws test3 error: %s\n", toad_script_get_error(ctx));
      check_equal(rc, 0);
      check_equal((int)toad_script_get_num(ctx, "to_caught"), 1);
      check_contains(toad_script_get_str(ctx, "to_msg"), "timed out");
      check_equal((int)toad_script_get_num(ctx, "c_ok"), 1);
      check_equal((int)toad_script_get_num(ctx, "c_caught"), 1);

      /* Destroy script ctx with both WS client and WS server still live */
      toad_script_free(ctx);
    }
  }
}
