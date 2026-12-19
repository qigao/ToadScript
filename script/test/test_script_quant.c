#include "../src/internal.h"
#include <toad/types.h>
#include "tinytest.h"
#include "file/fs.h"
#include <toad/script.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

typedef struct {
  toad_script_ctx_t *ctx;
  const char *script;
  int result;
} script_coro_arg_t;

static unsigned long ts_test_nonce(void) {
  static unsigned long counter = 0;
  return ((unsigned long)time(NULL) << 16) ^ (unsigned long)clock() ^ ++counter;
}

static void ts_test_make_name(char *buf, size_t buf_size, const char *prefix, const char *suffix) {
  const char *tail = suffix ? suffix : "";
  if (!buf || buf_size == 0 || !prefix) return;
  snprintf(buf, buf_size, "%s_%lu%s", prefix, ts_test_nonce(), tail);
}

static toad_value_t test_triple_fn(size_t argc, toad_value_t *args, toad_env_t *env, void *user_data) {
  (void)user_data;
  if (argc != 1 || args[0].type != TOAD_VAL_NUMBER) {
    return (toad_value_t){TOAD_VAL_NUMBER, .data.number = 0.0};
  }
  return (toad_value_t){TOAD_VAL_NUMBER, .data.number = args[0].data.number * 3.0};
}


spec("toad_script_quant") {
  describe("Stock Research: TA-Lib Scripts") {
    it("SMA crossover signal generation") {
      // Scenario: A researcher loads daily closing prices and generates
      // buy/sell signals based on SMA(5) crossing above/below SMA(10).
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_load_plugin(ctx, "ta");

      const char *script =
          // Simulated daily close prices (20 days of uptrend then pullback)
          "close = [100, 101, 102, 104, 106, "
          "108, 110, 112, 115, 118, "
          "          120, 119, 117, 115, 113, 112, 114, 116, 118, 120]; "

          // Compute fast and slow SMAs
          "sma_fast = ta.sma(close, 5); "
          "sma_slow = ta.sma(close, 10); "

          // Check the last bar: is fast SMA above slow SMA?
          // If yes → bullish signal (1), else bearish (0)
          "signal = if (sma_fast[19] > sma_slow[19]) { 1 } else { 0 }; "

          // Compute momentum via RSI
          "rsi = ta.rsi(close, 14); "
          "rsi_last = rsi[19]; "

          // Compute volatility
          "std = ta.stddev(close, 10, 1.0); "
          "vol_last = std[19];";

      int res = toad_script_run(ctx, script);
      if (res != 0) printf("SMA Crossover Error: %s\n", toad_script_get_error(ctx));
      check((res) == (0));

      // After pullback and recovery, fast SMA should be above slow SMA
      double signal = toad_script_get_num(ctx, "signal");
      printf("  Signal: %g (1=bullish, 0=bearish)\n", signal);

      double rsi_last = toad_script_get_num(ctx, "rsi_last");
      printf("  RSI(14): %.2f\n", rsi_last);
      check((rsi_last) > (0.0)); // RSI should be valid

      double vol_last = toad_script_get_num(ctx, "vol_last");
      printf("  Volatility (StdDev): %.4f\n", vol_last);
      check((vol_last) > (0.0)); // StdDev should be positive

      toad_script_free(ctx);
    }

    it("RSI oversold screener") {
      // Scenario: A researcher screens for oversold stocks (RSI < 30)
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_load_plugin(ctx, "ta");

      const char *script =
          // Stock A: strong downtrend (should be oversold)
          "stock_a = [50, 49, 47, 45, 43, 41, "
          "39, 37, 35, 33, "
          "            31, 30, 29, 28, 27]; "
          "rsi_a = ta.rsi(stock_a, 14);"
          "rsi_a_last = rsi_a[14]; "
          "oversold_a = if (rsi_a_last < 30) { 1 } else { 0 }; "

          // Stock B: strong uptrend (should be overbought)
          "stock_b = [50, 52, 54, 56, 58, 60, 62, 64, 66, 68, "
          "            70, 72, 74, 76, 78]; "
          "rsi_b = ta.rsi(stock_b, 14);"
          "rsi_b_last = rsi_b[14]; "
          "overbought_b = if (rsi_b_last > 70) { 1 } else { 0 };";

      int res = toad_script_run(ctx, script);
      if (res != 0) printf("RSI Screener Error: %s\n", toad_script_get_error(ctx));
      check((res) == (0));

      double rsi_a = toad_script_get_num(ctx, "rsi_a_last");
      double rsi_b = toad_script_get_num(ctx, "rsi_b_last");
      printf("  Stock A RSI: %.2f (downtrend)\n", rsi_a);
      printf("  Stock B RSI: %.2f (uptrend)\n", rsi_b);

      // Downtrend stock should have lower RSI than uptrend stock
      check((rsi_a) < (rsi_b));

      toad_script_free(ctx);
    }

    it("Multi-indicator confluence scoring") {
      // Scenario: A researcher combines multiple indicators into a
      // composite score to rank stocks. Score range: 0 (bearish) to 100 (bullish).
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_load_plugin(ctx, "ta");

      const char *script =
          // 20 bars of price data with clear uptrend
          "close = [100, 102, 104, 103, 105, "
          "107, 109, 108, 110, 112, "
          "          114, 116, 115, 117, 119, 121, 123, 122, 124, 126]; "
          "high  = [102, 104, 106, 105, 107, 109, 111, 110, 112, 114, "
          "          116, 118, 117, 119, 121, 123, 125, 124, 126, 128]; "
          "low   = [ 99, 101, 103, 102, 104, 106, 108, 107, 109, 111, "
          "          113, 115, 114, 116, 118, 120, 122, 121, 123, 125]; "

          // --- Indicator 1: Trend (SMA crossover) ---
          "sma5  = ta.sma(close, 5); "
          "sma10 = ta.sma(close, 10); "
          "trend_score = if (sma5[19] > sma10[19]) { 25 } else { 0 }; "

          // --- Indicator 2: Momentum (RSI) ---
          "rsi = ta.rsi(close, 14); "
          "rsi_val = rsi[19]; "
          "mom_score = if (rsi_val > 50 and rsi_val < 70) { 25 } "
          "             else { if (rsi_val >= 70) { 10 } else { 0 } }; "

          // --- Indicator 3: Volatility (ATR normalized) ---
          "atr = ta.atr(high, low, close, 14); "
          "atr_pct = atr[19] / close[19] * 100; "
          "vol_score = if (atr_pct < 3) { 25 } else { 10 }; "

          // --- Indicator 4: Price position (above EMA) ---
          "ema20 = ta.ema(close, 20); "
          "pos_score = if (close[19] > ema20[19]) { 25 } else { 0 }; "

          // --- Composite Score ---
          "total_score = trend_score + mom_score + vol_score + pos_score;";

      int res = toad_script_run(ctx, script);
      if (res != 0) printf("Confluence Error: %s\n", toad_script_get_error(ctx));
      check((res) == (0));

      double total = toad_script_get_num(ctx, "total_score");
      double trend = toad_script_get_num(ctx, "trend_score");
      double mom = toad_script_get_num(ctx, "mom_score");
      double vol = toad_script_get_num(ctx, "vol_score");
      double pos = toad_script_get_num(ctx, "pos_score");

      printf("  Confluence Score: %.0f / 100\n", total);
      printf("    Trend:    %.0f/25\n", trend);
      printf("    Momentum: %.0f/25\n", mom);
      printf("    Vol:      %.0f/25\n", vol);
      printf("    Position: %.0f/25\n", pos);

      // In a clear uptrend, the total score should be high
      check((total) > (50.0));

      toad_script_free(ctx);
    }

    it("Options pricing: BSM call vs put parity") {
      // Scenario: A researcher verifies put-call parity:
      // C - P = S * e^(-qT) - K * e^(-rT)  (for q=0: C - P ≈ S - K*e^(-rT))
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_load_plugin(ctx, "ta");

      const char *script =
          // S=100, K=100, T=1yr, r=5%, sigma=20%
          "call = ta.bsm_call([100], [100], "
          "[1], [0.05], [0.2]); "
          "put  = ta.bsm_put([100], [100], [1], [0.05], [0.2]); "
          "call_price = call[0]; "
          "put_price  = put[0]; "

          // Put-call parity: C - P ≈ S - K*e^(-rT) = 100 - 100*e^(-0.05) ≈ 4.877
          "parity = call_price - put_price; "

          // Greeks
          "delta_c = bsm_delta_call([100], [100], [1], [0.05], [0.2]); "
          "delta_p = bsm_delta_put([100], [100], [1], [0.05], [0.2]); "
          "dc = delta_c[0]; "
          "dp = delta_p[0]; "

          // Delta parity: delta_call - delta_put ≈ e^(-qT) ≈ 1 (for q=0)
          "delta_parity = dc - dp;";

      int res = toad_script_run(ctx, script);
      if (res != 0) printf("Options Error: %s\n", toad_script_get_error(ctx));
      check((res) == (0));

      double call_p = toad_script_get_num(ctx, "call_price");
      double put_p = toad_script_get_num(ctx, "put_price");
      double parity = toad_script_get_num(ctx, "parity");
      double dc = toad_script_get_num(ctx, "dc");
      double dp = toad_script_get_num(ctx, "dp");

      printf("  Call: $%.4f\n", call_p);
      printf("  Put:  $%.4f\n", put_p);
      printf("  C - P: $%.4f (expected ~4.877)\n", parity);
      printf("  Delta Call: %.4f\n", dc);
      printf("  Delta Put:  %.4f\n", dp);

      // Put-call parity check: C - P ≈ 4.877
      check(fabs((double)(parity) - (double)(4.877)) <= (double)(0.1));

      // Call should be more expensive than put for ATM with positive rate
      check((call_p) > (put_p));

      // Delta parity: delta_c - delta_p ≈ 1
      double delta_parity = toad_script_get_num(ctx, "delta_parity");
      check(fabs((double)(delta_parity) - (double)(1.0)) <= (double)(0.05));

      toad_script_free(ctx);
    }

    it("CSV data pipeline: split -> analyze -> score") {
      // Scenario: A researcher loads CSV price data from a string,
      // splits it into a vector, and runs TA analysis.
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_load_plugin(ctx, "ta");

      const char *script =
          // Simulated CSV close prices (comma-separated)
          "csv_data = "
          "\"100,102,104,103,105,107,109,108,110,112\"; "

          // Parse CSV into a numeric vector
          "prices = split(csv_data, \",\"); "

          // Compute indicators on the parsed data
          "sma3 = ta.sma(prices, 3); "
          "ema3 = ta.ema(prices, 3); "

          // Last values
          "last_price = prices[9]; "
          "last_sma = sma3[9]; "
          "last_ema = ema3[9]; "

          // Simple trend check
          "trend = if (last_price > last_sma and last_price > last_ema) { 1 } else { 0 };";

      int res = toad_script_run(ctx, script);
      if (res != 0) printf("CSV Pipeline Error: %s\n", toad_script_get_error(ctx));
      check((res) == (0));

      double last_price = toad_script_get_num(ctx, "last_price");
      double last_sma = toad_script_get_num(ctx, "last_sma");
      double last_ema = toad_script_get_num(ctx, "last_ema");
      double trend = toad_script_get_num(ctx, "trend");

      printf("  Last Price: %.2f\n", last_price);
      printf("  SMA(3):    %.2f\n", last_sma);
      printf("  EMA(3):    %.2f\n", last_ema);
      printf("  Trend:     %s\n", trend > 0 ? "BULLISH" : "BEARISH");

      check(fabs((double)(last_price) - (double)(112.0)) <= (double)(0.1));

      toad_script_free(ctx);
    }
  }

  describe("Function Syntax") {
    it("defines and calls a named function") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "function double_val(x) { "
                           "  return x * 2; "
                           "}"
                           "res = double_val(21);";

      check((toad_script_run(ctx, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx, "res")) - (double)(42.0)) <= (double)(0.001));
      toad_script_free(ctx);
    }

    it("supports recursive functions") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "function factorial(n) { "
                           "  if (n <= 1) { return 1; } "
                           "  else { return n * factorial(n - 1); } "
                           "};"
                           "res = factorial(5);";

      check((toad_script_run(ctx, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx, "res")) - (double)(120.0)) <= (double)(0.001));
      toad_script_free(ctx);
    }

    it("should enforce recursion limits on MIR function calls") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "function descend(n) { "
                           "  if (n <= 0) { return 0; } "
                           "  return descend(n - 1) + 1; "
                           "};"
                           "res = descend(100000);";
      check_not_null(ctx);
      if (!ctx) return;
      ctx->env.max_recursion = 32;
      check(toad_script_run(ctx, script) != 0);
      check(ctx->env.aborted != 0);
      check(toad_script_get_error_code(ctx) != TOAD_SCRIPT_ERROR_NONE);
      toad_script_free(ctx);
    }

    it("should enforce recursion limits through specialized HOF calls") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "function apply(f, n) { return f(n); };"
                           "function descend(n) { "
                           "  if (n <= 0) { return 0; } "
                           "  return descend(n - 1) + 1; "
                           "};"
                           "res = apply(descend, 100000);";
      check_not_null(ctx);
      if (!ctx) return;
      ctx->env.max_recursion = 32;
      check(toad_script_run(ctx, script) != 0);
      check(ctx->env.aborted != 0);
      check(toad_script_get_error_code(ctx) != TOAD_SCRIPT_ERROR_NONE);
      toad_script_free(ctx);
    }

    it("should enforce recursion limits through mutually recursive MIR calls") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "function even(n) { "
                           "  if (n <= 0) { return 0; } "
                           "  return odd(n - 1); "
                           "};"
                           "function odd(n) { "
                           "  if (n <= 0) { return 1; } "
                           "  return even(n - 1); "
                           "};"
                           "res = even(100000);";
      check_not_null(ctx);
      if (!ctx) return;
      ctx->env.max_recursion = 32;
      check(toad_script_run(ctx, script) != 0);
      check(ctx->env.aborted != 0);
      check(toad_script_get_error_code(ctx) != TOAD_SCRIPT_ERROR_NONE);
      toad_script_free(ctx);
    }
  }

  describe("Modules") {
    it("should support importing external scripts") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);

      // Write it using native file_write (or just setup beforehand? native is easier if we have
      // ctx) But we can use toad_script_run to write it!
      toad_script_run(ctx, "write_file(\"utils.toad\", "
                            "\"var MODULE_VERSION = 2.0; function square(x) { return x * x; };\");");

      // Main script
      const char *script = "import(\"utils.toad\"); "
                           "res = square(5); "
                           "ver = MODULE_VERSION;";

      check((toad_script_run(ctx, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx, "res")) - (double)(25.0)) <= (double)(0.1));
      check(fabs((double)(toad_script_get_num(ctx, "ver")) - (double)(2.0)) <= (double)(0.1));

      // Clean up
      toad_script_run(ctx, "file_remove(\"utils.toad\");");
      toad_script_free(ctx);
    }

    it("should resolve nested relative script imports from run_file") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *util_src = "function helper(x) { return x + 1; };";
      const char *child_src = "import(\"./utils.toad\");";
      const char *main_src = "import(\"sub/child.toad\"); res = helper(7);";
      char root_dir[SALTS_FS_MAX_PATH];
      char sub_dir[SALTS_FS_MAX_PATH];
      char main_path[SALTS_FS_MAX_PATH];
      char child_path[SALTS_FS_MAX_PATH];
      char util_path[SALTS_FS_MAX_PATH];
      fs_buf_t buf;

      ts_test_make_name(root_dir, sizeof(root_dir), "_ts_import_rel", "");
      check((fs_mkdir(root_dir, 0755)) == (0));
      check((fs_path_join(sub_dir, sizeof(sub_dir), root_dir, "sub")) == (0));
      check((fs_mkdir(sub_dir, 0755)) == (0));
      check((fs_path_join(main_path, sizeof(main_path), root_dir, "main.toad")) == (0));
      check((fs_path_join(child_path, sizeof(child_path), sub_dir, "child.toad")) == (0));
      check((fs_path_join(util_path, sizeof(util_path), sub_dir, "utils.toad")) == (0));

      buf = fs_buf_init((char *)util_src, strlen(util_src));
      check((fs_write_file(util_path, &buf)) == (0));
      buf = fs_buf_init((char *)child_src, strlen(child_src));
      check((fs_write_file(child_path, &buf)) == (0));
      buf = fs_buf_init((char *)main_src, strlen(main_src));
      check((fs_write_file(main_path, &buf)) == (0));

      check((toad_script_run_file(ctx, main_path)) == (0));
      check(fabs((double)(toad_script_get_num(ctx, "res")) - (double)(8.0)) <= (double)(0.001));

      check((fs_unlink(main_path)) == (0));
      check((fs_unlink(child_path)) == (0));
      check((fs_unlink(util_path)) == (0));
      check((fs_rmdir(sub_dir)) == (0));
      check((fs_rmdir(root_dir)) == (0));
      toad_script_free(ctx);
    }

    it("should only treat .toad files as script imports") {
      const char *suffixes[] = {".tbs", ".ts", ".toad.bak", ".TOAD"};
      const char *imports[] = {"import", "import_module"};
      const char *source = "legacy_value = 7;";
      for (size_t i = 0; i < sizeof(suffixes) / sizeof(suffixes[0]); ++i) {
        char path[SALTS_FS_MAX_PATH], script[SALTS_FS_MAX_PATH + 64];
        ts_test_make_name(path, sizeof(path), "_unsupported_script", suffixes[i]);
        fs_buf_t buf = fs_buf_init((char *)source, strlen(source));
        check_equal(fs_write_file(path, &buf), 0);
        for (size_t j = 0; j < sizeof(imports) / sizeof(imports[0]); ++j) {
          toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
          check_not_null(ctx);
          snprintf(script, sizeof(script), "%s(\"%s\");", imports[j], path);
          check_equal(toad_script_run(ctx, script), -1);
          check_equal(toad_script_get_num(ctx, "legacy_value"), 0.0);
          toad_script_free(ctx);
        }
        check_equal(fs_unlink(path), 0);
      }
    }

    it("should return explicit script exports as a module map") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *module_src = "load_count = load_count + 1; "
                               "function add1(x) { return x + 1; }; "
                               "export(\"add1\"); "
                               "export(\"answer\", 41); "
                               "export(\"load_count\");";
      char module_path[SALTS_FS_MAX_PATH];
      char script[512];
      fs_buf_t buf;

      ts_test_make_name(module_path, sizeof(module_path), "_ts_export_mod", ".toad");
      buf = fs_buf_init((char *)module_src, strlen(module_src));
      check((fs_write_file(module_path, &buf)) == (0));

      snprintf(script, sizeof(script),
               "var load_count = 0; "
               "var m1 = import(\"%s\"); "
               "var m2 = import(\"%s\"); "
               "var f = m1.add1; "
               "var res = f(4) + m2.answer; "
               "var loads = m2.load_count;",
               module_path, module_path);

      check((toad_script_run(ctx, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx, "res")) - (double)(46.0)) <= (double)(0.001));
      check(fabs((double)(toad_script_get_num(ctx, "loads")) - (double)(1.0)) <= (double)(0.001));

      check((fs_unlink(module_path)) == (0));
      toad_script_free(ctx);
    }

    it("should import a script module without leaking globals") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *module_src = "shared = 99; "
                               "secret = 5; "
                               "function add_secret(x) { return x + secret; }; "
                               "export(\"add_secret\"); "
                               "export(\"shared\");";
      char module_path[SALTS_FS_MAX_PATH];
      char script[640];
      fs_buf_t buf;

      ts_test_make_name(module_path, sizeof(module_path), "_ts_isolated_mod", ".toad");
      buf = fs_buf_init((char *)module_src, strlen(module_src));
      check((fs_write_file(module_path, &buf)) == (0));

      snprintf(script, sizeof(script),
               "shared = 7; "
               "var mod = import_module(\"%s\"); "
               "var f = mod.add_secret; "
               "var out = f(3); "
               "var exported_shared = mod.shared; "
               "var global_shared = shared;",
               module_path);

      check((toad_script_run(ctx, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx, "out")) - (double)(8.0)) <= (double)(0.001));
      check(fabs((double)(toad_script_get_num(ctx, "exported_shared")) - (double)(99.0)) <= (double)(0.001));
      check(fabs((double)(toad_script_get_num(ctx, "global_shared")) - (double)(7.0)) <= (double)(0.001));
      check_equal(toad_script_run(ctx, "var leaked_secret = secret;"), -1);
      check_contains(toad_script_get_error(ctx), "Undefined variable 'secret'");

      check((fs_unlink(module_path)) == (0));
      toad_script_free(ctx);
    }
  }

  describe("Static script modules") {
    static toad_script_ctx_t *ctx;
    before_each() {
      ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      check_not_null(ctx);
    }
    after_each() { toad_script_free(ctx); }

    it("exports every declared binding from one statement including nested patterns") {
      char path[128], code[512];
      ts_test_make_name(path, sizeof(path), "_export_list", ".toad");
      const char *src =
          "export const base=39,[n,{value:extra}]=[1,{value:2}],total=base+n+extra;"
          "export let x:number=40,y:number=x+2;export var first=base,second=y;";
      fs_buf_t buf = fs_buf_init((char *)src, strlen(src));
      check_equal(fs_write_file(path, &buf), 0);
      snprintf(code, sizeof(code),
               "import {base,n,extra,total,x,y,first,second} from './%s';"
               "a=base+n+extra;b=total;c=x+y-40;d=first+second-39;", path);
      int rc = toad_script_run(ctx, code);
      check_equal(fs_unlink(path), 0);
      if (rc) fprintf(stderr, "Declaration exports: %s\n", toad_script_get_error(ctx));
      check_equal(rc, 0);
      check_equal(toad_script_get_num(ctx, "a"), 42.0);
      check_equal(toad_script_get_num(ctx, "b"), 42.0);
      check_equal(toad_script_get_num(ctx, "c"), 42.0);
      check_equal(toad_script_get_num(ctx, "d"), 42.0);
    }

    it("resolves named, namespace and default imports from one isolated instance") {
      char path[128], code[1024];
      ts_test_make_name(path, sizeof(path), "_ts_static", ".toad");
      const char *src =
          "export {twice as doubleIt, answer};"
          "let state = 1; const answer = 40;"
          "export function bump(n:number):number { state+=n; return twice(state); }"
          "function twice(n:number):number { return n*2; }"
          "export default function get(){return state;}"
          "export const precise = 9007199254740993;";
      fs_buf_t buf = fs_buf_init((char *)src, strlen(src));
      check_equal(fs_write_file(path, &buf), 0);
      snprintf(code, sizeof(code),
               "let state=200; first=advance(2);"
               "import read, {bump as advance, answer, doubleIt, precise} from './%s';"
               "import * as mod from '%s'; import '././%s';"
               "second=mod.bump(1);same=read();total=answer+doubleIt(1);"
               "exact=precise-9007199254740992;outside=state;",
               path, path, path);
      int rc = toad_script_run(ctx, code);
      check_equal(fs_unlink(path), 0);
      if (rc) fprintf(stderr, "%s\n", toad_script_get_error(ctx));
      check_equal(rc, 0);
      check_equal(toad_script_get_num(ctx, "first"), 6.0);
      check_equal(toad_script_get_num(ctx, "second"), 8.0);
      check_equal(toad_script_get_num(ctx, "same"), 4.0);
      check_equal(toad_script_get_num(ctx, "outside"), 200.0);
      check_equal(toad_script_get_num(ctx, "total"), 42.0);
      check_equal(toad_script_get_num(ctx, "exact"), 1.0);
      check_equal(toad_script_run(ctx, "later=advance(1);"), 0);
      check_equal(toad_script_get_num(ctx, "later"), 10.0);
      check_equal(toad_script_run(ctx, "advance=4;"), -1);
      check_contains(toad_script_get_error(ctx), "constant");
    }

    it("detects cycles by resolved path and forgets failed loads") {
      char a[128], b[128], first[320], second[320], code[320];
      ts_test_make_name(a, sizeof(a), "_ts_a", ".toad");
      ts_test_make_name(b, sizeof(b), "_ts_b", ".toad");
      snprintf(first, sizeof(first), "import {n} from './%s';export const value=n+1;", b);
      snprintf(second, sizeof(second), "import '././%s';export const n=41;", a);
      snprintf(code, sizeof(code), "import {value} from '%s';out=value;", a);
      fs_buf_t ab = fs_buf_init(first, strlen(first));
      fs_buf_t bb = fs_buf_init(second, strlen(second));
      check_equal(fs_write_file(a, &ab), 0);
      check_equal(fs_write_file(b, &bb), 0);
      int failed = toad_script_run(ctx, code);
      char reason[512];
      snprintf(reason, sizeof(reason), "%s", toad_script_get_error(ctx));
      const char *fixed = "export const n=41;";
      bb = fs_buf_init((char *)fixed, strlen(fixed));
      check_equal(fs_write_file(b, &bb), 0);
      int recovered = toad_script_run(ctx, code);
      check_equal(fs_unlink(a), 0);
      check_equal(fs_unlink(b), 0);
      check_equal(failed, -1);
      check_contains(reason, "cyclic");
      if (recovered) fprintf(stderr, "%s\n", toad_script_get_error(ctx));
      check_equal(recovered, 0);
      check_equal(toad_script_get_num(ctx, "out"), 42.0);
    }

    it("rejects embedded NUL before evaluating any file prefix or resolving module names") {
      char path[128], code[256];
      ts_test_make_name(path, sizeof(path), "_ts_nul", ".toad");
      char source[] = "marker=42;\0marker=99;";
      fs_buf_t buf = fs_buf_init(source, sizeof(source)-1);
      check_equal(fs_write_file(path, &buf),0);
      check_equal(toad_script_run(ctx,"marker=1;"),0);
      int file_rc = toad_script_run_file(ctx,path);
      char message[512];
      snprintf(message,sizeof(message),"%s",toad_script_get_error(ctx));
      snprintf(code,sizeof(code),"import '%s';",path);
      int import_rc = toad_script_run(ctx,code);
      check_equal(fs_unlink(path),0);
      check_equal(file_rc,-1);
      check_contains(message,"embedded NUL");
      check_equal(import_rc,-1);
      check_contains(toad_script_get_error(ctx),"embedded NUL");
      check_equal(toad_script_get_num(ctx,"marker"),1.0);
      check_equal(toad_script_run(ctx,"import('core\\u0000x');"),-1);
      check_contains(toad_script_get_error(ctx),"invalid module path");
      check_equal(toad_script_run(ctx,"import_module('bad.toad\\x00x');"),-1);
      check_contains(toad_script_get_error(ctx),"invalid module path");
    }

    it("rejects missing bindings, duplicate exports and non-script imports") {
      char path[128], code[320];
      ts_test_make_name(path, sizeof(path), "_ts_bad_exports", ".toad");
      const char *src = "export const a=5; export {a};";
      fs_buf_t buf = fs_buf_init((char *)src, strlen(src));
      check_equal(fs_write_file(path, &buf), 0);
      snprintf(code, sizeof(code), "import {a, missing} from '%s';", path);
      int failed = toad_script_run(ctx, code);
      char reason[512];
      snprintf(reason, sizeof(reason), "%s", toad_script_get_error(ctx));
      src = "export const a=5;";
      buf = fs_buf_init((char *)src, strlen(src));
      check_equal(fs_write_file(path, &buf), 0);
      int missing = toad_script_run(ctx, code);
      check_equal(fs_unlink(path), 0);
      check_equal(failed, -1);
      check_contains(reason, "duplicate");
      check_equal(missing, -1);
      check_contains(toad_script_get_error(ctx), "missing named export");
      check_equal(toad_script_run(ctx, "value=a;"), -1);
      check_contains(toad_script_get_error(ctx), "before initialization");
      check_equal(toad_script_run(ctx, "import 'bad.ts';"), -1);
      check_contains(toad_script_get_error(ctx), ".toad");
    }

    it("rejects malformed clauses and statement boundaries before execution") {
      const char *bad[] = {
          "let a=1 let b=2;", "1 2;", "let a=1 return a;", "let x=1 const y=2;",
          "import {a as} from 'm.toad';", "import {a} 'm.toad';", "import a from a;",
          "import * from 'm.toad';", "import {default} from 'm.toad';",
          "export 42;", "export {x as};", "export default const a=1;",
          "function f(){import 'x.toad';}", "if(true){export let x=1;}"};
      for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); ++i) {
        check_equal(toad_script_run(ctx, bad[i]), -1);
        check_equal(toad_script_get_error_code(ctx), TOAD_SCRIPT_ERROR_PARSE);
      }
      check_equal(toad_script_run(ctx, "let a=1\nlet b=2\nout=a+b"), 0);
      check_equal(toad_script_get_num(ctx, "out"), 3.0);
    }
  }

  describe("Compile/Exec Separation") {
    it("should compile once and exec twice with different x") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_compiled_t *compiled = toad_script_compile(ctx, "y = x * 2;");
      check_not_null(compiled);

      toad_script_bind_num(ctx, "x", 5.0);
      toad_script_exec(ctx, compiled);

      check(fabs((double)(toad_script_get_num(ctx, "y")) - (double)(10.0)) <= (double)(0.001));

      toad_script_bind_num(ctx, "x", 100.0);
      toad_script_exec(ctx, compiled);
      check(fabs((double)(toad_script_get_num(ctx, "y")) - (double)(200.0)) <= (double)(0.001));

      toad_script_compiled_free(compiled);
      toad_script_free(ctx);
    }

    it("keeps compiled syntax storage immutable across repeated string and slice operations") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_BARE);
      check_not_null(ctx);
      toad_script_compiled_t *plan = toad_script_compile(ctx,
          "s='Hello world'.toUpper().substr(0,5).toLowerCase();"
          "v=[10,20,22,40][1..3];answer=v[0]+v[1];");
      check_not_null(plan);
      size_t initial = mem_pool_total_used(plan->program.root->arena);
      size_t allocated = mem_pool_total_allocated(plan->program.root->arena);
      for (size_t i = 0; i < 2048; ++i) {
        int rc = toad_script_exec(ctx, plan);
        if (rc || toad_script_get_num(ctx, "answer") != 42.0) {
          check_equal(rc, 0);
          check_equal(toad_script_get_num(ctx, "answer"), 42.0);
          break;
        }
      }
      check_equal(toad_script_get_str(ctx, "s"), "hello");
      check_equal(mem_pool_total_used(plan->program.root->arena), initial);
      check_equal(mem_pool_total_allocated(plan->program.root->arena), allocated);
      toad_script_compiled_free(plan);
      check_equal(toad_script_get_str(ctx, "s"), "hello");
      toad_script_free(ctx);
    }

    it("executes alternating plans without recompiling or disturbing the prepared program") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_BARE);
      char source[] = "y=x+1;";
      toad_script_compiled_t *plus = toad_script_compile(ctx, source);
      memset(source, '?', sizeof(source) - 1);
      toad_script_compiled_t *twice = toad_script_compile(ctx, "y=x*2;");
      check_not_null(plus);
      check_not_null(twice);
      check_equal(toad_script_compile_ast(ctx, "y=42;"), 0);
      toad_script_enable_jit_stats(ctx, 1);
      uint64_t before = toad_script_get_jit_stats(ctx)->compile_count;
      size_t bytes = ctx->ast_bytes;
      check_equal(toad_script_exec(ctx, plus), -1);
      check_contains(toad_script_get_error(ctx), "Undefined variable");
      for (int i = 0; i < 256; ++i) {
        toad_script_bind_num(ctx, "x", i);
        check_equal(toad_script_exec(ctx, (i & 1) ? plus : twice), 0);
        check_equal(toad_script_get_num(ctx, "y"), (double)((i & 1) ? i + 1 : i * 2));
      }
      check_equal(toad_script_get_jit_stats(ctx)->compile_count, before);
      check_equal(ctx->ast_bytes, bytes);
      check_equal(toad_script_exec_ast(ctx), 0);
      check_equal(toad_script_get_num(ctx, "y"), 42.0);
      toad_script_compiled_free(plus);
      toad_script_compiled_free(twice);
      toad_script_free(ctx);
    }

    it("keeps a compiled rolling calculation stable across a million rebound inputs") {
      enum { BATCH = 4096, RUNS = 256 };
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_BARE);
      check_not_null(ctx);
      check_equal(toad_script_run(ctx,
          "function create(){let level:number=0;"
          "return (values:number[]):number=>{"
          "for(let i=0;i<values.length;++i){level+=(values[i]-level)*0.125;}"
          "return level;};}update=create();"),0);
      toad_script_compiled_t *plan=toad_script_compile(ctx,"value=update(batch);");
      check_not_null(plan);
      toad_script_memory_stats_t warm={0}, end={0};
      double samples[BATCH];
      double expected=0.0;
      for (int round=0;round<RUNS;++round) {
        for (int i=0;i<BATCH;++i) {
          int t=round*BATCH+i;
          samples[i]=(double)((t*131+17)%4093-2046)/64.0;
          expected+=(samples[i]-expected)*0.125;
        }
        check_equal(toad_script_bind_vec(ctx,"batch",samples,BATCH),0);
        /* The script binding owns the input independently of the host. */
        samples[BATCH-1]=0.0;
        int rc=toad_script_exec(ctx,plan);
        if (rc!=0) fprintf(stderr,"Batch %d failed: %s\n",round,toad_script_get_error(ctx));
        check_equal(rc,0);
        check_true(fabs(toad_script_get_num(ctx,"value")-expected)<1e-12);
        if (round==3) check_equal(toad_script_get_memory_stats(ctx,&warm),0);
      }
      check_equal(toad_script_get_memory_stats(ctx,&end),0);
      check_equal(end.context_bytes,warm.context_bytes);
      check_equal(end.scratch_bytes,warm.scratch_bytes);
      check_equal(end.task_bytes,warm.task_bytes);
      toad_script_bind_str(ctx,"batch","wrong type");
      check_equal(toad_script_exec(ctx,plan),-1);
      check_contains(toad_script_get_error(ctx),"Type error");
      double last=42.0;
      check_equal(toad_script_bind_vec(ctx,"batch",&last,1),0);
      check_equal(toad_script_exec(ctx,plan),0);
      expected+=(last-expected)*0.125;
      check_true(fabs(toad_script_get_num(ctx,"value")-expected)<1e-12);
      toad_script_compiled_free(plan);
      toad_script_free(ctx);
    }

    it("keeps typed plans independent of compilation contexts and escaping functions") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_BARE);
      toad_script_compiled_t *plan = toad_script_compile(ctx,
          "type Box={n:number};function add(box:Box):number{return box.n+x;}"
          "let f=(n:number):number=>add({n:n});result=f(2);");
      check_not_null(plan);
      toad_script_free(ctx);
      toad_script_ctx_t *a = toad_script_init(TOAD_SCRIPT_INIT_BARE);
      toad_script_ctx_t *b = toad_script_init(TOAD_SCRIPT_INIT_BARE);
      toad_script_bind_num(a, "x", 10);
      toad_script_bind_num(b, "x", 40);
      check_equal(toad_script_exec(a, plan), 0);
      check_equal(toad_script_exec(b, plan), 0);
      toad_script_compiled_free(plan);
      check_equal(toad_script_get_num(a, "result"), 12.0);
      check_equal(toad_script_get_num(b, "result"), 42.0);
      toad_script_free(b);
      check_equal(toad_script_run(a, "saved=f(3);"), 0);
      check_equal(toad_script_get_num(a, "saved"), 13.0);
      check_equal(toad_script_run(a, "bad=f('not a number');"), -1);
      check_contains(toad_script_get_error(a), "Type error");
      toad_script_free(a);
    }

    it("charges the borrowed tree to the execution budget before side effects") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_BARE);
      toad_script_compiled_t *plan = toad_script_compile(ctx, "marker=42;");
      check_not_null(plan);
      toad_script_memory_stats_t stats;
      check_equal(toad_script_get_memory_stats(ctx, &stats), 0);
      toad_script_memory_policy_t policy;
      check_equal(toad_script_memory_policy_init(TOAD_SCRIPT_MEMORY_SANDBOX, &policy), 0);
      policy.max_context_bytes = stats.context_bytes + stats.scratch_bytes + stats.task_bytes + 1;
      policy.max_task_bytes = policy.max_external_value_bytes = policy.max_context_bytes;
      check_equal(toad_script_set_memory_policy(ctx, &policy), 0);
      check_equal(toad_script_exec(ctx, plan), -1);
      check_equal(toad_script_get_error_code(ctx), TOAD_SCRIPT_ERROR_OOM);
      check_equal(toad_script_get_num(ctx, "marker"), 0.0);
      check_equal(ctx->ast_bytes, (size_t)0);
      toad_script_compiled_free(plan);
      toad_script_free(ctx);
    }

    it("should return NULL on compile error") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_compiled_t *compiled = toad_script_compile(ctx, "x = 10 + * 5");
      check_null(compiled);
      toad_script_free(ctx);
    }
  }

  describe("Vector Data Channel") {
    it("rejects host rebindings that violate a declaration without retaining the inputs") {
      toad_script_ctx_t *ctx=toad_script_init(TOAD_SCRIPT_INIT_BARE);
      check_not_null(ctx);
      check_equal(toad_script_run(ctx,
          "const fixed=[41];let count:number=42;let payload:number[]=[40];"),0);
      double data[128]={0};
      toad_script_memory_stats_t warm, end;
      check_equal(toad_script_bind_vec(ctx,"fixed",data,128),-1);
      check_equal(toad_script_get_error_code(ctx),TOAD_SCRIPT_ERROR_ARGUMENT);
      check_equal(toad_script_get_memory_stats(ctx,&warm),0);
      for (int i=0;i<256;++i) {
        check_equal(toad_script_bind_vec(ctx,"fixed",data,128),-1);
        check_equal(toad_script_bind_vec(ctx,"count",data,128),-1);
        toad_script_bind_str(ctx,"count","wrong type");
        check_contains(toad_script_get_error(ctx),"Type error");
        toad_script_bind_num(ctx,"fixed",0);
        check_contains(toad_script_get_error(ctx),"constant");
      }
      check_equal(toad_script_get_memory_stats(ctx,&end),0);
      check_equal(end.context_bytes,warm.context_bytes);
      check_equal(toad_script_bind_vec(ctx,"payload",data,SIZE_MAX),-1);
      check_equal(toad_script_bind_vec(ctx,"payload",NULL,1),-1);
      check_equal(toad_script_bind_vec(ctx,"",data,1),-1);
      toad_script_bind_str(ctx,"payload",NULL);
      check_equal(toad_script_get_error_code(ctx),TOAD_SCRIPT_ERROR_ARGUMENT);
      data[0]=42;
      check_equal(toad_script_bind_vec(ctx,"payload",data,1),0);
      check_equal(toad_script_get_error_code(ctx),TOAD_SCRIPT_ERROR_NONE);
      check_equal(toad_script_run(ctx,"a=fixed[0];b=count;c=payload[0];"),0);
      check_equal(toad_script_get_num(ctx,"a"),41.0);
      check_equal(toad_script_get_num(ctx,"b"),42.0);
      check_equal(toad_script_get_num(ctx,"c"),42.0);
      toad_script_free(ctx);
    }

    it("should inject double[] from C and read back from script") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      double data[] = {1.0, 2.0, 3.0, 4.0, 5.0};
      check((toad_script_bind_vec(ctx, "v", data, 5)) == (0));

      check((toad_script_run(ctx, "s = "
                                         "vec.sum(v); a = vec.avg(v);")) == (0));
      check(fabs((double)(toad_script_get_num(ctx, "s")) - (double)(15.0)) <= (double)(0.001));
      check(fabs((double)(toad_script_get_num(ctx, "a")) - (double)(3.0)) <= (double)(0.001));

      toad_script_free(ctx);
    }

    it("should extract vector from script back to C") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      check((toad_script_run(ctx, "v = "
                                         "split(\"10,20,30\", \",\");")) == (0));

      const double *out = NULL;
      size_t out_len = 0;
      check((toad_script_get_vec(ctx, "v", &out, &out_len)) == (0));
      check(((int)out_len) == (3));
      check(fabs((double)(out[0]) - (double)(10.0)) <= (double)(0.001));
      check(fabs((double)(out[1]) - (double)(20.0)) <= (double)(0.001));
      check(fabs((double)(out[2]) - (double)(30.0)) <= (double)(0.001));

      toad_script_free(ctx);
    }

    it("should return -1 for not-found vector") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const double *out = NULL;
      size_t out_len = 0;
      check((toad_script_get_vec(ctx, "nonexistent", &out, &out_len)) == (-1));
      toad_script_free(ctx);
    }
  }

  describe("String Variable Access") {
    it("should roundtrip set_var_str and get_var_str") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_bind_str(ctx, "greeting", "hello world");
      const char *val = toad_script_get_str(ctx, "greeting");
      check_not_null(val);
      check((strcmp(val, "hello world")) == (0));
      toad_script_free(ctx);
    }

    it("should return NULL for wrong type") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_bind_num(ctx, "num", 42.0);
      const char *val = toad_script_get_str(ctx, "num");
      check_null(val);
      toad_script_free(ctx);
    }
  }

  describe("User Function Registration") {
    it("should bind C function and call from script") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);

      toad_script_bind_func(ctx, "triple", test_triple_fn, NULL);
      check((toad_script_run(ctx, "r = triple(7);")) == (0));
      check(fabs((double)(toad_script_get_num(ctx, "r")) - (double)(21.0)) <= (double)(0.001));

      toad_script_free(ctx);
    }
  }

  describe("Error Propagation") {
    it("should abort on wrong arg type") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      int res = toad_script_run(ctx, "r = vec.avg(42);");
      check((res) == (-1));
      toad_script_free(ctx);
    }

    it("should not abort on runtime failure like missing file") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      int res = toad_script_run(ctx, "data = "
                                      "read_file(\"nonexistent_file_xyz.txt\");");
      check((res) == (0));
      toad_script_free(ctx);
    }
  }

  describe("Grammar: Compound Assignment") {
    it("should support += -= *= /=") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "x = 10; "
                           "x += 5; " // 15
                           "x -= 3; " // 12
                           "x *= 2; " // 24
                           "x /= 4;"; // 6
      check((toad_script_run(ctx, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx, "x")) - (double)(6.0)) <= (double)(0.001));
      toad_script_free(ctx);
    }
  }

  describe("Grammar: For Loop") {
    it("should support for(init; cond; post) { body }") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "sum = 0; "
                           "for (i = 0; i < 10; i += 1) { "
                           "  sum += i; "
                           "}";
      check((toad_script_run(ctx, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx, "sum")) - (double)(45.0)) <= (double)(0.001)); // 0+1+...+9
      toad_script_free(ctx);
    }
  }

  describe("Grammar: Vector Slicing") {
    it("should support arr[start..end] slicing") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "v = [10, 20, 30, 40, 50]; "
                           "s = v[1..4]; "
                           "l = vec.len(s); "
                           "total = vec.sum(s);";
      check((toad_script_run(ctx, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx, "l")) - (double)(3.0)) <= (double)(0.001));      // elements at index 1,2,3
      check(fabs((double)(toad_script_get_num(ctx, "total")) - (double)(90.0)) <= (double)(0.001)); // 20+30+40
      toad_script_free(ctx);
    }
  }

  describe("Containers") {
    it("should use broad truthiness for containers") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = ""
                           "m0 = map{}; "
                           "m1 = map{a: 1}; "
                           "l0 = list(); "
                           "l1 = list(42); "
                           "miss1 = m1.nope; "
                           "miss2 = m1[\"nope\"]; "
                           "tm0 = if (m0) { 1 } else { 0 }; "
                           "tm1 = if (m1) { 1 } else { 0 }; "
                           "tl0 = if (l0) { 1 } else { 0 }; "
                           "tl1 = if (l1) { 1 } else { 0 };";
      int res = toad_script_run(ctx, script);
      if (res != 0) printf("Container contract Error: %s\n", toad_script_get_error(ctx));
      check((res) == (0));
      check(fabs((double)(toad_script_get_num(ctx, "miss1")) - (double)(0.0)) <= (double)(0.001));
      check(fabs((double)(toad_script_get_num(ctx, "miss2")) - (double)(0.0)) <= (double)(0.001));
      check(fabs((double)(toad_script_get_num(ctx, "tm0")) - (double)(0.0)) <= (double)(0.001));
      check(fabs((double)(toad_script_get_num(ctx, "tm1")) - (double)(1.0)) <= (double)(0.001));
      check(fabs((double)(toad_script_get_num(ctx, "tl0")) - (double)(0.0)) <= (double)(0.001));
      check(fabs((double)(toad_script_get_num(ctx, "tl1")) - (double)(1.0)) <= (double)(0.001));
      toad_script_free(ctx);
    }
  }

  describe("Canonical fin Plugin Functions") {
    it("should bind strategy.kelly from CMeta and preserve interpreter/JIT parity") {
      const char *source = "k = strategy.kelly(0.6, 0.02, 0.015);";
      toad_script_ctx_t *interp = toad_script_init(TOAD_SCRIPT_INIT_BARE);
      toad_script_ctx_t *jit = toad_script_init(TOAD_SCRIPT_INIT_BARE);
      toad_plugin_function_view_t view = {0};
      int found = 0;

      check_not_null(interp);
      check_not_null(jit);
      check_equal(toad_script_load_plugin(interp, "fin"), 0);
      check_equal(toad_script_load_plugin(jit, "fin"), 0);

      for (size_t i = 0u; i < interp->plugin_count; ++i) {
        if (toad_plugin_find_bound_function(
                interp->plugins[i], "strategy.kelly", &view)) {
          found = 1;
          break;
        }
      }

      check_true(found);
      check_not_null(view.entry);
      if (view.entry) {
        check_equal(view.entry->kind, CMETA_PLUGIN_EXPORT_FUNCTION);
        check_not_null(view.entry->value.function.desc);
        check_not_null(view.entry->value.function.abi);
        check_equal(view.entry->value.function.desc->param_count, (size_t)3u);
        check_equal(
            view.entry->value.function.desc->result_flags,
            (cmeta_result_flags)CMETA_RESULT_VALUE);
        check_true(cmeta_effects_are_pure(
            view.entry->value.function.desc->effects));
      }

      check_equal(toad_script_run_ast(interp, source), 0);
      check_equal(toad_script_run_jit(jit, source), 0);
      check(fabs(toad_script_get_num(interp, "k") - 0.3) <= 1e-9);
      check(fabs(toad_script_get_num(jit, "k") - 0.3) <= 1e-9);

      toad_script_free(jit);
      toad_script_free(interp);
    }
  }

  describe("Quant: Risk Metrics") {
    it("should compute VaR, CVaR, Kelly criterion") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_load_plugin(ctx, "fin");
      const char *script =
          " returns = [-0.02, 0.01, -0.03, "
          "0.02, 0.01, -0.01, 0.03, -0.02, 0.01, -0.04, "
          "            0.02, 0.01, -0.01, 0.03, -0.02, 0.01, -0.03, 0.02, 0.01, -0.01]; "
          "vh = strategy.var_hist(returns, 0.95); "
          "vp = strategy.var_param(returns, 0.95); "
          "cv = strategy.cvar(returns, 0.95); "
          "k = strategy.kelly(0.6, 0.02, 0.015);";
      int res = toad_script_run(ctx, script);
      if (res != 0) printf("Risk Metrics Error: %s\n", toad_script_get_error(ctx));
      check((res) == (0));

      double vh = toad_script_get_num(ctx, "vh");
      double vp = toad_script_get_num(ctx, "vp");
      double cv = toad_script_get_num(ctx, "cv");
      double k = toad_script_get_num(ctx, "k");
      printf("  VaR(hist): %.4f\n", vh);
      printf("  VaR(param): %.4f\n", vp);
      printf("  CVaR: %.4f\n", cv);
      printf("  Kelly: %.4f\n", k);

      // VaR should be positive (loss magnitude)
      check((vh) > (0.0));
      // Kelly should be positive for profitable strategy
      check((k) > (0.0));

      toad_script_free(ctx);
    }

    it("should compute drawdown stats") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_load_plugin(ctx, "fin");
      const char *script = "equity = [100, "
                           "105, 103, 108, 106, 110, 107, 112, 115, 113]; "
                           "dd = strategy.drawdown(equity); "
                           "dd_stats = strategy.drawdown_stats(equity);";
      int res = toad_script_run(ctx, script);
      if (res != 0) printf("Drawdown Error: %s\n", toad_script_get_error(ctx));
      check((res) == (0));

      // dd should be a vector of same length
      const double *dd_data = NULL;
      size_t dd_len = 0;
      check((toad_script_get_vec(ctx, "dd", &dd_data, &dd_len)) == (0));
      check(((int)dd_len) == (10));

      toad_script_free(ctx);
    }
  }

  describe("Quant: Signal Detection") {
    it("should detect crossover and crossunder") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_load_plugin(ctx, "ta");
      const char *script = " fast = [1, 3, 5, 4, 2, 4, 6]; "
                           "slow = [2, 2, 4, 5, 3, 3, 5]; "
                           "co = ta.crossover(fast, slow); "
                           "cu = ta.crossunder(fast, slow); "
                           "co_len = vec.len(co); "
                           "cu_len = vec.len(cu);";
      int res = toad_script_run(ctx, script);
      if (res != 0) printf("Signal Error: %s\n", toad_script_get_error(ctx));
      check((res) == (0));

      check(fabs((double)(toad_script_get_num(ctx, "co_len")) - (double)(7.0)) <= (double)(0.001));
      check(fabs((double)(toad_script_get_num(ctx, "cu_len")) - (double)(7.0)) <= (double)(0.001));

      toad_script_free(ctx);
    }
  }

  describe("Quant: Candlestick Patterns") {
    it("should detect doji and hammer patterns") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_load_plugin(ctx, "ta");
      const char *script =
          // Doji: open ≈ close, long shadows
          "o = [100, 100, 100, 100, 100]; "
          "h = [105, 105, 105, 105, 105]; "
          "l = [ 95,  95,  95,  95,  95]; "
          "c = [100.1, 100.2, 99.9, 100, 100.1]; "
          "doji = ta.candle_doji(o, h, l, c, 0.1); "
          "hammer = ta.candle_hammer(o, h, l, c); "
          "doji_len = vec.len(doji); "
          "hammer_len = vec.len(hammer);";
      int res = toad_script_run(ctx, script);
      if (res != 0) printf("Candle Error: %s\n", toad_script_get_error(ctx));
      check((res) == (0));

      check(fabs((double)(toad_script_get_num(ctx, "doji_len")) - (double)(5.0)) <= (double)(0.001));
      check(fabs((double)(toad_script_get_num(ctx, "hammer_len")) - (double)(5.0)) <= (double)(0.001));

      toad_script_free(ctx);
    }
  }

  describe("Quant: Portfolio Optimization") {
    it("should compute minimum variance weights") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_load_plugin(ctx, "fin");
      const char *script =
          // 2x2 covariance matrix (2 assets): [var1, cov12, cov21, var2]
          "cov = [0.04, 0.01, 0.01, 0.09]; "
          "w = strategy.pf_min_variance(cov); "
          "w_len = vec.len(w);";
      int res = toad_script_run(ctx, script);
      if (res != 0) printf("Portfolio Error: %s\n", toad_script_get_error(ctx));
      check((res) == (0));

      const double *w_data = NULL;
      size_t w_len = 0;
      check((toad_script_get_vec(ctx, "w", &w_data, &w_len)) == (0));
      check(((int)w_len) == (2));

      // Weights should sum to ~1
      double w_sum = w_data[0] + w_data[1];
      printf("  Weights: [%.4f, %.4f] sum=%.4f\n", w_data[0], w_data[1], w_sum);
      check(fabs((double)(w_sum) - (double)(1.0)) <= (double)(0.05));

      toad_script_free(ctx);
    }
    it("should compute minimum variance weights for three assets") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_load_plugin(ctx, "fin");
      const char *script =
          "cov = [0.04, 0.01, 0.00, "
          "       0.01, 0.09, 0.02, "
          "       0.00, 0.02, 0.16]; "
          "w = strategy.pf_min_variance(cov);";
      int res = toad_script_run(ctx, script);
      if (res != 0) printf("Portfolio 3 Asset Error: %s\n", toad_script_get_error(ctx));
      check((res) == (0));

      const double *w_data = NULL;
      size_t w_len = 0;
      check((toad_script_get_vec(ctx, "w", &w_data, &w_len)) == (0));
      check(((int)w_len) == (3));
      check(fabs((double)(w_data[0] + w_data[1] + w_data[2]) - (double)(1.0)) <= (double)(0.001));

      toad_script_free(ctx);
    }

    it("should not expose finance risk helpers through ta aliases") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      check((toad_script_load_plugin(ctx, "ta")) == (0));
      check((toad_script_load_plugin(ctx, "fin")) == (0));

      const char *script = "returns = [-0.02, 0.01, -0.03]; "
                           "bad = try { ta.var_hist(returns, 0.95); 0 } catch (e) { 1 };";
      int res = toad_script_run(ctx, script);
      check((res) == (0));
      check(fabs((double)(toad_script_get_num(ctx, "bad")) - (double)(1.0)) <= (double)(0.001));

      toad_script_free(ctx);
    }
  }

}
