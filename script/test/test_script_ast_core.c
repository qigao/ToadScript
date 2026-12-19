#include "../src/internal.h"
#include "tinytest.h"
#include <toad/script.h>
#include <toad/engine.h>
#include "../src/host/api_internal.h"
#include <math.h>
#include <stdio.h>
#include <string.h>

#define EPS 1e-9

static toad_value_t legacy_native_conflict(size_t arg_count,
                                             toad_value_t *args,
                                             toad_env_t *env,
                                             void *user_data) {
  (void)arg_count;
  (void)args;
  (void)env;
  if (user_data) (*(size_t *)user_data)++;
  return toad_val_num(7.0);
}

static toad_script_status_t legacy_host_conflict(
    void *user_data, const toad_script_value_view_t *args, size_t arg_count,
    toad_script_host_result_builder_t *builder) {
  toad_script_value_view_t value = {.kind = TOAD_SCRIPT_VALUE_NUMBER};
  (void)args;
  (void)arg_count;
  if (user_data) (*(size_t *)user_data)++;
  value.as.number = 90.0;
  return toad_script_host_result_set_value(builder, &value);
}


static toad_value_t retained_closure_bytes(size_t argc, toad_value_t *args,
                                           toad_env_t *env, void *user_data) {
  (void)argc;
  (void)args;
  (void)user_data;
  return toad_val_num((double)toad_env_closure_chain_bytes(env));
}

spec("toad_script_ast_core") {
  describe("Language execution") {
    static toad_script_ctx_t *ctx;

    before_each() { ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT); }
    after_each() { toad_script_free(ctx); }

    it("preserves bindings and exception payloads when an operand throws") {
      check_equal(toad_script_run(ctx,
          "function fail(){throw 7;} x=5; caught=0;"
          "try {x=fail();} catch(e){caught=e;}"
          "try {const y=fail();} catch(e){} y=9;"
          "try {throw fail();} catch(e){caught=e;}"), 0);
      check_equal(toad_script_get_num(ctx, "x"), 5.0);
      check_equal(toad_script_get_num(ctx, "y"), 9.0);
      check_equal(toad_script_get_num(ctx, "caught"), 7.0);
    }

    it("evaluates the member receiver before arguments and stops on a receiver error") {
      check_equal(toad_script_run(ctx,
          "trace=0; caught=0;"
          "function receiver(){trace=trace*10+1; return \"abc\";}"
          "function arg(){trace=trace*10+2; return \"b\";}"
          "function fail(){throw 7;}"
          "index=receiver().index_of(arg());"
          "try {fail().index_of(arg());} catch(e){caught=e;}"), 0);
      check_equal(toad_script_get_num(ctx, "trace"), 12.0);
      check_equal(toad_script_get_num(ctx, "index"), 1.0);
      check_equal(toad_script_get_num(ctx, "caught"), 7.0);
    }

    it("keeps the selected receiver alive when an argument rebinds it") {
      check_equal(toad_script_run(ctx,
          "text=\"abc\"; xs=list(1,2);"
          "function new_text(){text=\"zzz\"; return \"b\";}"
          "function new_list(){xs=list(9); return 2;}"
          "index=text.index_of(new_text()); present=xs.contains(new_list());"
          "new_count=xs.length();"), 0);
      check_equal(toad_script_get_num(ctx, "index"), 1.0);
      check_equal(toad_script_get_num(ctx, "present"), 1.0);
      check_equal(toad_script_get_num(ctx, "new_count"), 1.0);
    }

    it("appends a snapshot of the list itself and keeps copied bindings independent") {
      check_equal(toad_script_run(ctx,
          "xs=list(1,2,3,4); other=xs; n=xs.push(xs);"
          "before=xs[4]; xs.push(map{answer:42});"
          "saved=before.length(); original=other.length();"
          "read=()=>xs.length(); captured=read(); item=xs[5].answer;"), 0);
      check_equal(toad_script_get_num(ctx, "n"), 5.0);
      check_equal(toad_script_get_num(ctx, "saved"), 4.0);
      check_equal(toad_script_get_num(ctx, "original"), 4.0);
      check_equal(toad_script_get_num(ctx, "captured"), 6.0);
      check_equal(toad_script_get_num(ctx, "item"), 42.0);
    }

    it("resolves the list binding after push arguments finish") {
      check_equal(toad_script_run(ctx,
          "xs=list(1,2); function replace(){xs=list(8);return 9;}"
          "n=xs.push(replace()); first=xs[0]; last=xs[1];"
          "function fail(){throw 7;} caught=0;"
          "try {xs.push(fail());} catch(e){caught=e;} size=xs.length();"), 0);
      check_equal(toad_script_get_num(ctx, "n"), 2.0);
      check_equal(toad_script_get_num(ctx, "first"), 8.0);
      check_equal(toad_script_get_num(ctx, "last"), 9.0);
      check_equal(toad_script_get_num(ctx, "caught"), 7.0);
      check_equal(toad_script_get_num(ctx, "size"), 2.0);
    }

    it("reports failed list writes to a constant binding") {
      check_equal(toad_script_run(ctx,
          "const xs=list(1); errors=0;"
          "try {xs.push(2);} catch(e){errors+=1;}"
          "try {xs.pop();} catch(e){errors+=1;} size=xs.length();"), 0);
      check_equal(toad_script_get_num(ctx, "errors"), 2.0);
      check_equal(toad_script_get_num(ctx, "size"), 1.0);
    }

    it("keeps earlier list arguments stable across append and expansion") {
      check_equal(toad_script_run(ctx,
          "function first(values,n){return values[0];}"
          "xs=list(1,2,3,4); previous=first(xs,xs.push(5));"
          "size=xs.length();"), 0);
      check_equal(toad_script_get_num(ctx, "previous"), 1.0);
      check_equal(toad_script_get_num(ctx, "size"), 5.0);
    }

    it("iterates the original list when the loop body appends to it") {
      check_equal(toad_script_run(ctx,
          "xs=list(1,2,3,4); sum=0;"
          "for (x in xs) { sum+=x; xs.push(x); } size=xs.length();"), 0);
      check_equal(toad_script_get_num(ctx, "sum"), 10.0);
      check_equal(toad_script_get_num(ctx, "size"), 8.0);
    }

    it("reads the selected list when the index expression grows or replaces it") {
      check_equal(toad_script_run(ctx,
          "xs=list(map{v:42},2,3,4);"
          "function grow(){xs.push(5); return 0;}"
          "function replace(){xs=list(9); return 0;}"
          "first=xs[grow()]; n=xs.length(); second=xs[replace()];"
          "a=first.v; b=second.v; c=xs[0];"), 0);
      check_equal(toad_script_get_num(ctx, "n"), 5.0);
      check_equal(toad_script_get_num(ctx, "a"), 42.0);
      check_equal(toad_script_get_num(ctx, "b"), 42.0);
      check_equal(toad_script_get_num(ctx, "c"), 9.0);
    }

    it("propagates index exceptions and rejects positions beyond the collection") {
      check_equal(toad_script_run(ctx,
          "xs=list(42); value=7; caught=0; errors=0;"
          "function fail(){throw 17;}"
          "try {value=xs[fail()];} catch(e){caught=e;}"
          "try {value=xs[4294967296];} catch(e){errors+=1;}"
          "try {value=xs[inf];} catch(e){errors+=1;}"
          "try {value=xs[nan];} catch(e){errors+=1;}"), 0);
      check_equal(toad_script_get_num(ctx, "caught"), 17.0);
      check_equal(toad_script_get_num(ctx, "errors"), 3.0);
      check_equal(toad_script_get_num(ctx, "value"), 7.0);
    }

    it("consumes switch break without breaking the enclosing loop") {
      const char *source =
          "total=0; for(i=0;i<3;i+=1){"
          "  switch(i){case 1: break; default: total+=1;} total+=10;"
          "} switch(1){default: break;} after=1;";
      check_equal(toad_script_compile_ast(ctx, source), 0);
      check_equal(toad_script_exec_ast(ctx), 0);
      check_equal(toad_script_get_num(ctx, "total"), 32.0);
      check_equal(toad_script_get_num(ctx, "after"), 1.0);
    }

    it("uses earlier parameters and captures while evaluating default arguments") {
      check_equal(toad_script_run(ctx,
          "function f(a,b=a+1){return b;}"
          "function make(n){return function(x=n){return x;};}"
          "function nested(n){return ()=>()=>((x=n)=>x);}"
          "function same(){const x=8; return function(x=x){return x;};}"
          "g=make(7); earlier=f(5); captured=g(); supplied=g(9);"
          "h=nested(11); i=h(); j=i(); deep=j();"
          "k=same(); same_name=k(); supplied_same_name=k(12);"), 0);
      check_equal(toad_script_get_num(ctx, "earlier"), 6.0);
      check_equal(toad_script_get_num(ctx, "captured"), 7.0);
      check_equal(toad_script_get_num(ctx, "supplied"), 9.0);
      check_equal(toad_script_get_num(ctx, "deep"), 11.0);
      check_equal(toad_script_get_num(ctx, "same_name"), 8.0);
      check_equal(toad_script_get_num(ctx, "supplied_same_name"), 12.0);
    }

    it("does not bind later defaults or run the body after a default throws") {
      check_equal(toad_script_run(ctx,
          "trace=0; caught=0; function fail(){throw 7;}"
          "function f(a=fail(),b=trace+=1){trace+=10; return b;}"
          "try {f();} catch(e){caught=e;}"), 0);
      check_equal(toad_script_get_num(ctx, "trace"), 0.0);
      check_equal(toad_script_get_num(ctx, "caught"), 7.0);
    }

    it("declares const in the current scope and rejects reassignment") {
      check_equal(toad_script_run(ctx,
          "x=1; caught=0;"
          "function f(){const x=2; try {x=3;} catch(e){caught+=1;} return x;}"
          "local=f(); const c=4; try {c=5;} catch(e){caught+=1;}"
          "left=9; try {[left,c]=[10,11];} catch(e){caught+=1;}"), 0);
      check_equal(toad_script_get_num(ctx, "x"), 1.0);
      check_equal(toad_script_get_num(ctx, "local"), 2.0);
      check_equal(toad_script_get_num(ctx, "c"), 4.0);
      check_equal(toad_script_get_num(ctx, "left"), 9.0);
      check_equal(toad_script_get_num(ctx, "caught"), 3.0);
    }

    it("applies the same float operators to literals and variables") {
      check_equal(toad_script_run(ctx,
          "a=1.0; b=1.0000000005; d=1e-16;"
          "literal=1.0==1.0000000005; bound=a==b; errors=0;"
          "try {1.0/1e-16;} catch(e){errors+=1;}"
          "try {1.0/d;} catch(e){errors+=1;}"), 0);
      check_equal(toad_script_get_num(ctx, "literal"), 1.0);
      check_equal(toad_script_get_num(ctx, "bound"), 1.0);
      check_equal(toad_script_get_num(ctx, "errors"), 2.0);
    }

    it("resolves forward calls and commits named redefinitions in source order") {
      check_equal(toad_script_run(ctx,
          "forward=f(); function f(){return 1;} first=f();"
          "function f(){return 2;} second=f();"), 0);
      check_equal(toad_script_get_num(ctx, "forward"), 1.0);
      check_equal(toad_script_get_num(ctx, "first"), 1.0);
      check_equal(toad_script_get_num(ctx, "second"), 2.0);
      check_equal(toad_script_run(ctx, "before=f(); function f(){return 3;} after=f();"), 0);
      check_equal(toad_script_get_num(ctx, "before"), 2.0);
      check_equal(toad_script_get_num(ctx, "after"), 3.0);
    }

    it("parses assignments and arrows on either side of a conditional") {
      check_equal(toad_script_run(ctx,
          "n=0; result=0 ? n=2 : n=7;"
          "f=0 ? x=>x+1 : x=>x+2; answer=f(5);"
          "set=()=>n=8; assigned=set();"), 0);
      check_equal(toad_script_get_num(ctx, "result"), 7.0);
      check_equal(toad_script_get_num(ctx, "answer"), 7.0);
      check_equal(toad_script_get_num(ctx, "assigned"), 8.0);
    }

    it("preserves the minimum signed integer as an int64 literal") {
      check_equal(toad_script_run(ctx,
          "min=-9223372036854775808; integer=is_int64(min);"
          "below=min < -9223372036854775807; truth=!!-9223372036854775808;"), 0);
      check_equal(toad_script_get_num(ctx, "integer"), 1.0);
      check_equal(toad_script_get_num(ctx, "below"), 1.0);
      check_equal(toad_script_get_num(ctx, "truth"), 1.0);
    }
  }

  describe("AST lifecycle") {
    it("hoists top-level functions and executes ordinary statements once") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_BARE);
      check_not_null(ctx);
      toad_script_bind_num(ctx, "calls", 0);
      const char *source = "calls=calls+1; answer=inc(41); function inc(x){return x+1;}";
      check_equal(toad_script_run(ctx, source), 0);
      check_equal(toad_script_get_num(ctx, "answer"), 42.0);
      check_equal(toad_script_run_jit(ctx, source), 0);
      check_equal(toad_script_get_num(ctx, "calls"), 2.0);
      toad_script_free(ctx);
    }

    it("keeps earlier closures and named function values across source replacement") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_BARE);
      check_equal(toad_script_run(ctx,
          "function inc(x){return x+1;} old=inc; delta=2; add=x=>x+delta;"), 0);
      for (int i = 0; i < 256; ++i) {
        char source[96];
        snprintf(source, sizeof(source), "function inc(x){return x+%d;}", i);
        check_equal(toad_script_run(ctx, source), 0);
      }
      check_equal(toad_script_run(ctx, "a=old(1); b=add(1); c=inc(1);"), 0);
      check_equal(toad_script_get_num(ctx, "a"), 2.0);
      check_equal(toad_script_get_num(ctx, "b"), 3.0);
      check_equal(toad_script_get_num(ctx, "c"), 256.0);
      toad_script_free(ctx);
    }

    it("bounds the retained bytes of a repeatedly executed definition") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_BARE);
      const char *source = "function record(x){return map {value:x};} v=record(42);";
      toad_script_memory_stats_t first, last;
      check_equal(toad_script_run(ctx, source), 0);
      check_equal(toad_script_get_memory_stats(ctx, &first), 0);
      for (int i = 0; i < 512; ++i)
        check_equal(toad_script_run(ctx, source), 0);
      check_equal(toad_script_get_memory_stats(ctx, &last), 0);
      check_equal(last.context_bytes, first.context_bytes);
      check_equal(toad_script_run(ctx, "answer=v.value;"), 0);
      check_equal(toad_script_get_num(ctx, "answer"), 42.0);
      toad_script_free(ctx);
    }

    it("reclaims superseded definitions and captures during one run") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_BARE);
      toad_script_bind_func(ctx, "closure_bytes", retained_closure_bytes, NULL);
      check_equal(toad_script_run(ctx,
          "function record(x){return map {value:x};}"
          "function capture(x){return y=>x+y;}"
          "for(i=0;i<1024;i=i+1){"
          "  function next(x){return x+1;}"
          "  saved=capture(i); record(i); record(i);"
          "  if(i==7){first=closure_bytes();}"
          "}"
          "last=closure_bytes(); answer=next(41); captured=saved(1);"), 0);
      check_equal(toad_script_get_num(ctx, "answer"), 42.0);
      check_equal(toad_script_get_num(ctx, "captured"), 1024.0);
      check_true(toad_script_get_num(ctx, "first") > 0.0);
      check_equal(toad_script_get_num(ctx, "last"), toad_script_get_num(ctx, "first"));
      toad_script_free(ctx);
    }

    it("bounds temporary class instances and recursive callbacks inside one execution") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_BARE);
      toad_script_bind_func(ctx, "closure_bytes", retained_closure_bytes, NULL);
      check_equal(toad_script_run(ctx,
          "class Record{value:number;constructor(n:number){this.value=n;}"
          "read(){return this.value;}}"
          "function make(n){let f=k=>k===0?n:f(k-1);return f;}"
          "saved=[];for(i=0;i<4096;i++){"
          "item=new Record(i);callback=make(i);"
          "if(i===42){saved.push(item.read,callback);}"
          "if(i===511){early=closure_bytes();}"
          "if(i===4095){late=closure_bytes();}}"
          "a=saved[0]();b=saved[1](3);c=callback(5);d=item.read();"), 0);
      check_equal(toad_script_get_num(ctx,"a"),42.0);
      check_equal(toad_script_get_num(ctx,"b"),42.0);
      check_equal(toad_script_get_num(ctx,"c"),4095.0);
      check_equal(toad_script_get_num(ctx,"d"),4095.0);
      check_true(toad_script_get_num(ctx,"early") > 0.0);
      check_true(toad_script_get_num(ctx,"late") <= 2 * toad_script_get_num(ctx,"early"));
      toad_script_free(ctx);
    }

    it("reclaims replaced list storage and preserves push and pop after a return") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_BARE);
      check_equal(toad_script_run(ctx, "function items(){return list(1,2,3,4);}"), 0);
      toad_script_memory_stats_t first, last;
      check_equal(toad_script_run(ctx, "xs=items();"), 0);
      check_equal(toad_script_get_memory_stats(ctx, &first), 0);
      for (int i = 0; i < 128; ++i)
        check_equal(toad_script_run(ctx, "xs=items();"), 0);
      check_equal(toad_script_get_memory_stats(ctx, &last), 0);
      check_equal(last.context_bytes, first.context_bytes);
      check_equal(toad_script_run(ctx, "len=xs.push(42); last=xs.pop();"), 0);
      check_equal(toad_script_get_num(ctx, "len"), 5.0);
      check_equal(toad_script_get_num(ctx, "last"), 42.0);
      toad_script_free(ctx);
    }

    it("keeps returned closures alive without accumulating previous results") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_BARE);
      check_equal(toad_script_run(ctx, "function make(x){return y=>x+y;}"), 0);
      toad_script_memory_stats_t first, last;
      check_equal(toad_script_run(ctx, "add=make(40);"), 0);
      check_equal(toad_script_get_memory_stats(ctx, &first), 0);
      for (int i = 0; i < 64; ++i)
        check_equal(toad_script_run(ctx, "add=make(40);"), 0);
      check_equal(toad_script_get_memory_stats(ctx, &last), 0);
      check_equal(last.context_bytes, first.context_bytes);
      check_equal(toad_script_run(ctx, "answer=add(2);"), 0);
      check_equal(toad_script_get_num(ctx, "answer"), 42.0);
      toad_script_free(ctx);
    }

    it("pins the selected callee and earlier arguments across rebinding") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_BARE);
      check_equal(toad_script_run(ctx,
          "function invoke(fn,other){return fn(1);}"
          "function replace(){f=x=>x+10;return 1;}"
          "f=x=>x+1; a=f(replace());"
          "f=x=>x+2; b=invoke(f,replace()); c=f(1);"), 0);
      check_equal(toad_script_get_num(ctx, "a"), 2.0);
      check_equal(toad_script_get_num(ctx, "b"), 3.0);
      check_equal(toad_script_get_num(ctx, "c"), 11.0);
      toad_script_free(ctx);
    }

    it("counts cached programs once and drops replaced slots") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_BARE);
      for (int i = 0; i < TS_JIT_CACHE_SIZE * 4; ++i) {
        char source[48];
        snprintf(source, sizeof(source), "x=%d;", i);
        check_equal(toad_script_run_jit(ctx, source), 0);
        check_equal(toad_script_run_jit(ctx, source), 0);
        check_equal(toad_script_get_num(ctx, "x"), (double)i);
      }
      size_t bytes = 0;
      for (size_t i = 0; i < TS_JIT_CACHE_SIZE; ++i)
        if (ctx->jit_cache[i].program) bytes += ctx->jit_cache[i].program->bytes;
      check_equal(ctx->ast_bytes, bytes);
      check_equal(toad_script_run(ctx, "x=;"), -1);
      check_equal(ctx->ast_bytes, bytes);
      check_equal(toad_script_exec_ast(ctx), 0);
      check_equal(toad_script_get_num(ctx, "x"), (double)(TS_JIT_CACHE_SIZE * 4 - 1));
      toad_script_free(ctx);
    }

    it("rejects a syntax tree over quota before script side effects") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_BARE);
      toad_script_memory_stats_t before;
      toad_script_memory_policy_t policy;
      check_equal(toad_script_get_memory_stats(ctx, &before), 0);
      check_equal(toad_script_memory_policy_init(TOAD_SCRIPT_MEMORY_SANDBOX, &policy), 0);
      policy.max_external_value_bytes = policy.max_task_bytes = 1;
      policy.max_context_bytes = before.context_bytes + 1;
      check_equal(toad_script_set_memory_policy(ctx, &policy), 0);
      check_equal(toad_script_run(ctx, "effect=42;"), -1);
      check_equal(toad_script_get_error_code(ctx), TOAD_SCRIPT_ERROR_OOM);
      check_equal(toad_script_get_num(ctx, "effect"), 0.0);
      check_equal(toad_script_run(ctx, "effect=1;"), -1);
      check_equal(toad_script_get_error_code(ctx), TOAD_SCRIPT_ERROR_STATE);
      toad_script_free(ctx);
    }

    it("charges the current syntax tree and releases superseded trees") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_BARE);
      toad_script_memory_stats_t before, first, last;
      check_equal(toad_script_get_memory_stats(ctx, &before), 0);
      check_equal(toad_script_run(ctx, "1+2;"), 0);
      check_equal(toad_script_get_memory_stats(ctx, &first), 0);
      check_true(first.context_bytes > before.context_bytes);
      for (int i = 0; i < 128; ++i)
        check_equal(toad_script_run(ctx, i % 2 ? "1+2;" : "3+4;"), 0);
      check_equal(toad_script_get_memory_stats(ctx, &last), 0);
      check_equal(last.context_bytes, first.context_bytes);
      toad_script_free(ctx);
    }
  }

  describe("prepare AST") {

    it("should compile a simple assignment") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      check_not_null(ctx);
      check((toad_script_compile_ast(ctx, "x = 42;")) == (0));
      toad_script_free(ctx);
    }

    it("should compile arithmetic expressions") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      check((toad_script_compile_ast(ctx, "a = 10; b = 20; c = a + b;")) == (0));
      toad_script_free(ctx);
    }

    it("should compile all binary operators") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      check((toad_script_compile_ast(
                       ctx, "a = 10; b = 3; c = a + b; d = a - b; e = a * b; f = a / b;")) == (0));
      toad_script_free(ctx);
    }

    it("should compile compound assignments") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      check((toad_script_compile_ast(ctx, "x = 10; x += 5; x -= 2; x *= 3; x /= 2;")) == (0));
      toad_script_free(ctx);
    }

    it("should compile comparison operators") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      check((toad_script_compile_ast(
                       ctx, "a = 10; b = 20; c = a < b; d = a > b; e = a == b; f = a != b;")) == (0));
      toad_script_free(ctx);
    }

    it("should compile a while loop") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      check((toad_script_compile_ast(ctx, "i = 0; while (i < 10) { i += 1; }")) == (0));
      toad_script_free(ctx);
    }

    it("should compile a for loop") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      check((toad_script_compile_ast(ctx, "sum = 0; for (i = 0; i < 100; i += 1) { sum += i; }")) == (0));
      toad_script_free(ctx);
    }

    it("should compile an if statement") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      check((toad_script_compile_ast(ctx, "x = 10; if (x > 5) { y = 1; }")) == (0));
      toad_script_free(ctx);
    }

    it("should compile if-else") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      check((toad_script_compile_ast(ctx, "x = 3; if (x > 5) { y = 1; } else { y = 0; }")) == (0));
      toad_script_free(ctx);
    }

    it("should compile logical AND/OR") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      check((toad_script_compile_ast(ctx, "a = 1; b = 0; c = a && b; d = a || b;")) == (0));
      toad_script_free(ctx);
    }

    it("should compile unary NOT") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      check((toad_script_compile_ast(ctx, "a = 1; b = !a;")) == (0));
      toad_script_free(ctx);
    }

    it("should compile modulo") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      check((toad_script_compile_ast(ctx, "a = 10; b = 3; c = a % b;")) == (0));
      toad_script_free(ctx);
    }

    it("should compile power") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      check((toad_script_compile_ast(ctx, "a = 2; b = a ^ 10;")) == (0));
      toad_script_free(ctx);
    }

    it("should compile do-while") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      check((toad_script_compile_ast(ctx, "i = 0; do { i += 1; } while (i < 10);")) == (0));
      toad_script_free(ctx);
    }

    it("should compile break/continue") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      check((toad_script_compile_ast(ctx, "sum = 0; for (i = 0; i < 20; i += 1) { if (i == 15) { "
                                        "break; } if (i % 2 == 0) { continue; } sum += i; }")) == (0));
      toad_script_free(ctx);
    }

    it("should compile function calls") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      check((toad_script_compile_ast(ctx, "x = sin(3.14);")) == (0));
      toad_script_free(ctx);
    }

    it("matches interpreter assignment capture only when an outer binding exists") {
      static const char *const local_script =
          "function next(){var x=0;x=x+1;return x;};first=next();second=next();";
      static const char *const outer_script =
          "x=0;function next(){x=x+1;return x;};first=next();second=next();";
      for (int with_outer = 0; with_outer <= 1; ++with_outer) {
        const char *script = with_outer ? outer_script : local_script;
        toad_script_ctx_t *tree = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
        toad_script_ctx_t *interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
        toad_script_ctx_t *jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
        check_equal(toad_script_run(tree, script), 0);
        check_equal(toad_script_run_ast(interp, script), 0);
        check_equal(toad_script_run_jit(jit, script), 0);
        check_equal(toad_script_get_num(interp, "first"), toad_script_get_num(tree, "first"));
        check_equal(toad_script_get_num(interp, "second"), toad_script_get_num(tree, "second"));
        check_equal(toad_script_get_num(jit, "first"), toad_script_get_num(tree, "first"));
        check_equal(toad_script_get_num(jit, "second"), toad_script_get_num(tree, "second"));
        check_equal(toad_script_get_num(tree, "first"), 1.0);
        check_equal(toad_script_get_num(tree, "second"), with_outer ? 2.0 : 1.0);
        toad_script_free(jit);
        toad_script_free(interp);
        toad_script_free(tree);
      }
    }

    it("keeps legacy callable precedence independent from host slot reorder") {
      static const char *const host_names[] = {
          "legacy_conflict", "abs", "script_conflict", "host_filler"};
      for (int use_interp = 0; use_interp <= 1; ++use_interp) {
        size_t native_calls = 0;
        size_t host_calls = 0;
        toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
        toad_script_result_t *result = NULL;
        toad_script_host_function_descriptor_t descriptor = {
            .struct_size = sizeof(descriptor), .min_arity = 1, .max_arity = 1};
        const char *script =
            "script_conflict=(a)=>a+2;"
            "native_result=legacy_conflict(5);"
            "builtin_result=abs(-4);"
            "script_result=script_conflict(5);";
        check_equal(toad_script_result_create(ctx, &result), TOAD_SCRIPT_STATUS_OK);
        toad_script_bind_func(ctx, "legacy_conflict", legacy_native_conflict, &native_calls);
        for (size_t i = 0; i < sizeof(host_names) / sizeof(host_names[0]); ++i) {
          descriptor.name = (toad_script_string_view_t){host_names[i], strlen(host_names[i])};
          check_equal(toad_script_context_register_host_function(
                          ctx, &descriptor, legacy_host_conflict, &host_calls, result),
                      TOAD_SCRIPT_STATUS_OK);
        }
        check_equal(use_interp ? toad_script_compile_ast(ctx, script)
                               : toad_script_compile_ast(ctx, script),
                    0);
        check_equal(ctx->active_host_modules, (size_t)0);
        descriptor.name = (toad_script_string_view_t){host_names[0], strlen(host_names[0])};
        check_equal(toad_script_context_unregister_host_function(
                        ctx, descriptor.name, result),
                    TOAD_SCRIPT_STATUS_OK);
        check_equal(toad_script_context_register_host_function(
                        ctx, &descriptor, legacy_host_conflict, &host_calls, result),
                    TOAD_SCRIPT_STATUS_OK);
        check_equal(use_interp ? toad_script_exec_ast(ctx)
                               : toad_script_exec_ast(ctx),
                    0);
        check_equal(toad_script_get_num(ctx, "native_result"), 7.0);
        check_equal(toad_script_get_num(ctx, "builtin_result"), 4.0);
        check_equal(toad_script_get_num(ctx, "script_result"), 7.0);
        check_equal(native_calls, (size_t)1);
        check_equal(host_calls, (size_t)0);
        toad_script_result_destroy(result);
        toad_script_free(ctx);
      }
    }

    it("should return -1 on NULL ctx") {
      check((toad_script_compile_ast(NULL, "x = 1;")) == (-1));
    }

    it("should return -1 on NULL script") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      check((toad_script_compile_ast(ctx, NULL)) == (-1));
      check(((int)toad_script_get_error_code(ctx)) == ((int)TOAD_SCRIPT_ERROR_ARGUMENT));
      toad_script_free(ctx);
    }

    it("does not freeze or reuse host slots in legacy lowering") {
      for (int use_interp = 0; use_interp <= 1; ++use_interp) {
        toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
        size_t host_calls = 0;
        toad_script_result_t *result = NULL;
        toad_script_host_function_descriptor_t descriptor = {
            .struct_size = sizeof(descriptor),
            .name = {"legacy_host_only", sizeof("legacy_host_only") - 1u},
            .min_arity = 1,
            .max_arity = 1};

        check_not_null(ctx);
        check_equal(toad_script_result_create(ctx, &result), TOAD_SCRIPT_STATUS_OK);
        check_equal(toad_script_context_register_host_function(
                        ctx, &descriptor, legacy_host_conflict, &host_calls, result),
                    TOAD_SCRIPT_STATUS_OK);
        check_equal(use_interp
                        ? toad_script_compile_ast(
                              ctx, "legacy_host_only_result=legacy_host_only(5);")
                        : toad_script_compile_ast(
                              ctx, "legacy_host_only_result=legacy_host_only(5);"),
                    0);
        check_equal(ctx->active_host_modules, (size_t)0);

        check_equal(toad_script_context_unregister_host_function(
                        ctx, descriptor.name, result),
                    TOAD_SCRIPT_STATUS_OK);
        descriptor.name = (toad_script_string_view_t){
            "legacy_replacement", sizeof("legacy_replacement") - 1u};
        check_equal(toad_script_context_register_host_function(
                        ctx, &descriptor, legacy_host_conflict, &host_calls, result),
                    TOAD_SCRIPT_STATUS_OK);
        check_equal(use_interp ? toad_script_exec_ast(ctx)
                               : toad_script_exec_ast(ctx),
                    -1);
        check_equal(host_calls, (size_t)0);

        toad_script_result_destroy(result);
        toad_script_free(ctx);
      }
    }

    it("should return -1 on invalid syntax") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      check((toad_script_compile_ast(ctx, "??? +++")) == (-1));
      check(((int)toad_script_get_error_code(ctx)) == ((int)TOAD_SCRIPT_ERROR_PARSE));
      check_not_null(strstr(toad_script_get_error(ctx), "line 1"));
      toad_script_free(ctx);
    }

    it("should compile and execute scripts with more than 128 variables") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      char script[4096];
      size_t len = 0;

      memset(script, 0, sizeof(script));
      for (int i = 0; i < 129; ++i) {
        len += (size_t)snprintf(script + len, sizeof(script) - len, "v%d = %d;", i, i);
      }

      check((toad_script_compile_ast(ctx, script)) == (0));
      check((toad_script_exec_ast(ctx)) == (0));
      check_null(strstr(toad_script_get_error(ctx), "variable limit exceeded"));
      check(fabs((double)(toad_script_get_num(ctx, "v0")) - (double)(0.0)) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx, "v64")) - (double)(64.0)) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx, "v128")) - (double)(128.0)) <= (double)(EPS));
      toad_script_free(ctx);
    }
  }

  describe("run_jit") {

    it("should run a simple assignment") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      check((toad_script_run_jit(ctx, "x = 42;")) == (0));
      toad_script_free(ctx);
    }

    it("should run arithmetic") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      check((toad_script_run_jit(ctx, "a = 10.5; b = 20.3; c = (a * b) + (a / b) - (a + b);")) == (0));
      toad_script_free(ctx);
    }

    it("should run a while loop") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      check((toad_script_run_jit(ctx, "sum = 0; i = 0; while (i < 100) { sum += i; i += 1; }")) == (0));
      toad_script_free(ctx);
    }

    it("should run a for loop") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      check((toad_script_run_jit(ctx, "sum = 0; for (i = 0; i < 1000; i += 1) { sum += i; }")) == (0));
      toad_script_free(ctx);
    }

    it("should run nested for loops") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      check((toad_script_run_jit(
              ctx,
              "sum = 0; for (i = 0; i < 10; i += 1) { for (j = 0; j < 10; j += 1) { sum += 1; } }")) == (0));
      toad_script_free(ctx);
    }

    it("should run if-else") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      check((toad_script_run_jit(ctx, "x = 10; if (x > 5) { y = 1; } else { y = 0; }")) == (0));
      toad_script_free(ctx);
    }

    it("should run compound assignments") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      check((toad_script_run_jit(ctx, "x = 100; x += 50; x -= 20; x *= 2; x /= 4;")) == (0));
      toad_script_free(ctx);
    }

    it("should return -1 on NULL ctx") { check((toad_script_run_jit(NULL, "x = 1;")) == (-1)); }

    it("should return -1 on NULL script") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      check((toad_script_run_jit(ctx, NULL)) == (-1));
      check(((int)toad_script_get_error_code(ctx)) == ((int)TOAD_SCRIPT_ERROR_ARGUMENT));
      toad_script_free(ctx);
    }

    it("should return -1 on invalid syntax") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      check((toad_script_run_jit(ctx, "??? +++")) == (-1));
      toad_script_free(ctx);
    }
  }

  describe("execute prepared AST") {

    it("should execute a pre-compiled module") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      check((toad_script_compile_ast(ctx, "x = 42;")) == (0));
      check((toad_script_exec_ast(ctx)) == (0));
      toad_script_free(ctx);
    }

    it("should execute repeatedly without crash") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      check((toad_script_compile_ast(ctx, "sum = 0; for (i = 0; i < 100; i += 1) { sum += i; }")) == (0));
      for (int n = 0; n < 100; n++) {
        check((toad_script_exec_ast(ctx)) == (0));
      }
      toad_script_free(ctx);
    }

    it("should return -1 on NULL ctx") { check((toad_script_exec_ast(NULL)) == (-1)); }

    it("should return -1 when no module compiled") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      check((toad_script_exec_ast(ctx)) == (-1));
      check(((int)toad_script_get_error_code(ctx)) == ((int)TOAD_SCRIPT_ERROR_STATE));
      toad_script_free(ctx);
    }
  }

  describe("AST interpreter") {
    it("should compile and execute a prepared AST module") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      check_not_null(ctx);

      check((toad_script_compile_ast(ctx, "x = 41; x += 1;")) == (0));
      check((toad_script_exec_ast(ctx)) == (0));
      check(fabs((double)(toad_script_get_num(ctx, "x")) - (double)(42.0)) <= (double)(EPS));

      toad_script_free(ctx);
    }

    it("should run a script through the AST interpreter") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      check_not_null(ctx);

      check((toad_script_run_ast(
                       ctx, "sum = 0; for (i = 0; i < 100; i += 1) { sum += i; }")) == (0));
      check(fabs((double)(toad_script_get_num(ctx, "sum")) - (double)(4950.0)) <= (double)(EPS));

      toad_script_free(ctx);
    }

    it("should match public AST interpreter entrypoint results") {
      toad_script_ctx_t *ctx_run = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_mir = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script =
          "class Counter { constructor(v) { this.value = v; } bump(x) { this.value = this.value + x; return this.value; } };"
          "c = new Counter(0);"
          "sum = 0;"
          "for (i = 0; i < 10; i += 1) { sum += c.bump(2); }";

      check_not_null(ctx_run);
      check_not_null(ctx_mir);
      check((toad_script_run(ctx_run, script)) == (0));
      check((toad_script_run_ast(ctx_mir, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_mir, "sum")) - (double)(toad_script_get_num(ctx_run, "sum"))) <= (double)(EPS));

      toad_script_free(ctx_run);
      toad_script_free(ctx_mir);
    }

    it("should return -1 when no prepared AST module is compiled") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      check_not_null(ctx);

      check((toad_script_exec_ast(ctx)) == (-1));

      toad_script_free(ctx);
    }
  }

  describe("compile then exec separation") {

    it("should compile once and exec many times") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      check((toad_script_compile_ast(ctx, "x = 1; x += 1;")) == (0));
      check((toad_script_exec_ast(ctx)) == (0));
      check((toad_script_exec_ast(ctx)) == (0));
      check((toad_script_exec_ast(ctx)) == (0));
      toad_script_free(ctx);
    }

    it("should handle recompilation") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      check((toad_script_compile_ast(ctx, "x = 1;")) == (0));
      check((toad_script_exec_ast(ctx)) == (0));
      check((toad_script_compile_ast(ctx, "y = 2;")) == (0));
      check((toad_script_exec_ast(ctx)) == (0));
      toad_script_free(ctx);
    }

    it("run_jit should equal compile + exec") {
      toad_script_ctx_t *ctx1 = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx2 = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "a = 5; b = 10; c = a + b;";
      check((toad_script_run_jit(ctx1, script)) == (0));
      check((toad_script_compile_ast(ctx2, script)) == (0));
      check((toad_script_exec_ast(ctx2)) == (0));
      toad_script_free(ctx1);
      toad_script_free(ctx2);
    }
  }

  describe("for loop correctness") {

    it("should handle for loop with large iteration count") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      check((toad_script_run_jit(ctx, "sum = 0; for (i = 0; i < 100000; i += 1) { sum += i; }")) == (0));
      toad_script_free(ctx);
    }

    it("should handle for loop with step > 1") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      check((toad_script_run_jit(ctx, "sum = 0; for (i = 0; i < 10; i += 2) { sum += i; }")) == (0));
      toad_script_free(ctx);
    }

    it("should handle for loop with zero iterations") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      check((toad_script_run_jit(ctx, "sum = 0; for (i = 10; i < 0; i += 1) { sum += i; }")) == (0));
      toad_script_free(ctx);
    }

    it("should handle nested for + if") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "count = 0;"
                           "for (i = 0; i < 20; i += 1) {"
                           "  if (i > 10) { count += 1; }"
                           "}";
      check((toad_script_run_jit(ctx, script)) == (0));
      toad_script_free(ctx);
    }
  }

  /* ===== Phase 1: New operator + control flow tests ===== */

  describe("logical operators") {

    it("should compute AND correctly") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      check((toad_script_run_jit(ctx, "a = 1 && 1; b = 1 && 0; c = 0 && 1; d = 0 && 0;")) == (0));
      check(fabs((double)(toad_script_get_num(ctx, "a")) - (double)(1.0)) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx, "b")) - (double)(0.0)) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx, "c")) - (double)(0.0)) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx, "d")) - (double)(0.0)) <= (double)(EPS));
      toad_script_free(ctx);
    }

    it("should compute OR correctly") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      check((toad_script_run_jit(ctx, "a = 1 || 1; b = 1 || 0; c = 0 || 1; d = 0 || 0;")) == (0));
      check(fabs((double)(toad_script_get_num(ctx, "a")) - (double)(1.0)) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx, "b")) - (double)(1.0)) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx, "c")) - (double)(1.0)) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx, "d")) - (double)(0.0)) <= (double)(EPS));
      toad_script_free(ctx);
    }

    it("should compute NOT correctly") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      check((toad_script_run_jit(ctx, "a = !0; b = !1; c = !5;")) == (0));
      check(fabs((double)(toad_script_get_num(ctx, "a")) - (double)(1.0)) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx, "b")) - (double)(0.0)) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx, "c")) - (double)(0.0)) <= (double)(EPS));
      toad_script_free(ctx);
    }

    it("should short-circuit AND") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      /* If AND short-circuits, the right side (x += 1) should not execute when left is 0 */
      check((toad_script_run_jit(ctx, "x = 10; y = 0 && (x = 99); r = x;")) == (0));
      check(fabs((double)(toad_script_get_num(ctx, "r")) - (double)(10.0)) <= (double)(EPS));
      toad_script_free(ctx);
    }

    it("should short-circuit OR") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      /* If OR short-circuits, the right side should not execute when left is truthy */
      check((toad_script_run_jit(ctx, "x = 10; y = 1 || (x = 99); r = x;")) == (0));
      check(fabs((double)(toad_script_get_num(ctx, "r")) - (double)(10.0)) <= (double)(EPS));
      toad_script_free(ctx);
    }
  }

  describe("modulo and power") {

    it("should compute modulo correctly") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      check((toad_script_run_jit(ctx, "a = 10 % 3; b = 7 % 2; c = 15 % 5;")) == (0));
      check(fabs((double)(toad_script_get_num(ctx, "a")) - (double)(1.0)) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx, "b")) - (double)(1.0)) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx, "c")) - (double)(0.0)) <= (double)(EPS));
      toad_script_free(ctx);
    }

    it("should compute power correctly") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      check((toad_script_run_jit(ctx, "a = 2 ^ 10; b = 3 ^ 3; c = 10 ^ 0;")) == (0));
      check(fabs((double)(toad_script_get_num(ctx, "a")) - (double)(1024.0)) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx, "b")) - (double)(27.0)) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx, "c")) - (double)(1.0)) <= (double)(EPS));
      toad_script_free(ctx);
    }
  }

  describe("do-while loop") {

    it("should execute body at least once") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      check((toad_script_run_jit(ctx, "x = 0; do { x += 1; } while (x < 0);")) == (0));
      check(fabs((double)(toad_script_get_num(ctx, "x")) - (double)(1.0)) <= (double)(EPS));
      toad_script_free(ctx);
    }

    it("should loop correctly") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      check((toad_script_run_jit(ctx, "sum = 0; i = 1; do { sum += i; i += 1; } while (i <= 10);")) == (0));
      check(fabs((double)(toad_script_get_num(ctx, "sum")) - (double)(55.0)) <= (double)(EPS));
      toad_script_free(ctx);
    }
  }

  describe("break and continue") {

    it("should break out of for loop") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      check((toad_script_run_jit(
              ctx, "sum = 0; for (i = 0; i < 100; i += 1) { if (i == 5) { break; } sum += i; }")) == (0));
      /* sum = 0+1+2+3+4 = 10 */
      check(fabs((double)(toad_script_get_num(ctx, "sum")) - (double)(10.0)) <= (double)(EPS));
      toad_script_free(ctx);
    }

    it("should continue in for loop") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      check((toad_script_run_jit(
              ctx,
              "sum = 0; for (i = 0; i < 10; i += 1) { if (i % 2 == 0) { continue; } sum += i; }")) == (0));
      /* sum = 1+3+5+7+9 = 25 */
      check(fabs((double)(toad_script_get_num(ctx, "sum")) - (double)(25.0)) <= (double)(EPS));
      toad_script_free(ctx);
    }

    it("should break out of while loop") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      check((toad_script_run_jit(ctx, "i = 0; while (i < 100) { if (i == 3) { break; } i += 1; }")) == (0));
      check(fabs((double)(toad_script_get_num(ctx, "i")) - (double)(3.0)) <= (double)(EPS));
      toad_script_free(ctx);
    }

    it("should break out of do-while loop") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      check((toad_script_run_jit(
                       ctx, "i = 0; do { if (i == 3) { break; } i += 1; } while (i < 100);")) == (0));
      check(fabs((double)(toad_script_get_num(ctx, "i")) - (double)(3.0)) <= (double)(EPS));
      toad_script_free(ctx);
    }
  }

  /* ===== Phase 3: Variable bridge tests ===== */

  describe("variable bridge") {

    it("should read variables back via toad_script_get_num after run_jit") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      check((toad_script_run_jit(ctx, "x = 42;")) == (0));
      check(fabs((double)(toad_script_get_num(ctx, "x")) - (double)(42.0)) <= (double)(EPS));
      toad_script_free(ctx);
    }

    it("should compute and store arithmetic results") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      check((toad_script_run_jit(ctx, "a = 10; b = 20; c = a + b;")) == (0));
      check(fabs((double)(toad_script_get_num(ctx, "a")) - (double)(10.0)) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx, "b")) - (double)(20.0)) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx, "c")) - (double)(30.0)) <= (double)(EPS));
      toad_script_free(ctx);
    }

    it("should compute for loop sum correctly") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      check((toad_script_run_jit(ctx, "sum = 0; for (i = 0; i < 100; i += 1) { sum += i; }")) == (0));
      check(fabs((double)(toad_script_get_num(ctx, "sum")) - (double)(4950.0)) <= (double)(EPS));
      toad_script_free(ctx);
    }

    it("should read pre-set variables inside JIT") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_bind_num(ctx, "input", 100.0);
      check((toad_script_run_jit(ctx, "result = input * 2;")) == (0));
      check(fabs((double)(toad_script_get_num(ctx, "result")) - (double)(200.0)) <= (double)(EPS));
      toad_script_free(ctx);
    }

    it("should handle compound assignments correctly") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      check((toad_script_run_jit(ctx, "x = 100; x += 50; x -= 20; x *= 2; x /= 4;")) == (0));
      /* (100+50-20)*2/4 = 130*2/4 = 65 */
      check(fabs((double)(toad_script_get_num(ctx, "x")) - (double)(65.0)) <= (double)(EPS));
      toad_script_free(ctx);
    }

    it("should handle if-else variable assignment") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      check((toad_script_run_jit(ctx, "x = 10; if (x > 5) { y = 1; } else { y = 0; }")) == (0));
      check(fabs((double)(toad_script_get_num(ctx, "y")) - (double)(1.0)) <= (double)(EPS));
      toad_script_free(ctx);
    }

    it("should handle nested loops with variable bridge") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      check((toad_script_run_jit(
              ctx,
              "sum = 0; for (i = 0; i < 10; i += 1) { for (j = 0; j < 10; j += 1) { sum += 1; } }")) == (0));
      check(fabs((double)(toad_script_get_num(ctx, "sum")) - (double)(100.0)) <= (double)(EPS));
      toad_script_free(ctx);
    }

    it("should match interpreter results") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "sum = 0; for (i = 1; i <= 50; i += 1) { sum += i * i; }";
      toad_script_run(ctx_interp, script);
      toad_script_run_jit(ctx_jit, script);
      check(fabs((double)(toad_script_get_num(ctx_jit, "sum")) - (double)(toad_script_get_num(ctx_interp, "sum"))) <= (double)(EPS));
      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }
  }

  /* ===== Phase 4: Function call bridge tests ===== */

  describe("function call bridge") {

    it("should call sin from JIT") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      check((toad_script_run_jit(ctx, "x = sin(0);")) == (0));
      check(fabs((double)(toad_script_get_num(ctx, "x")) - (double)(0.0)) <= (double)(EPS));
      toad_script_free(ctx);
    }

    it("should call abs from JIT") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      check((toad_script_run_jit(ctx, "x = abs(-42);")) == (0));
      check(fabs((double)(toad_script_get_num(ctx, "x")) - (double)(42.0)) <= (double)(EPS));
      toad_script_free(ctx);
    }

    it("should call max with 2 args") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      check((toad_script_run_jit(ctx, "x = max(10, 20);")) == (0));
      check(fabs((double)(toad_script_get_num(ctx, "x")) - (double)(20.0)) <= (double)(EPS));
      toad_script_free(ctx);
    }

    it("should call min with 2 args") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      check((toad_script_run_jit(ctx, "x = min(10, 20);")) == (0));
      check(fabs((double)(toad_script_get_num(ctx, "x")) - (double)(10.0)) <= (double)(EPS));
      toad_script_free(ctx);
    }

    it("should call functions in a loop") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      check((toad_script_run_jit(ctx, "sum = 0; for (i = 0; i < 10; i += 1) { sum += abs(-1); }")) == (0));
      check(fabs((double)(toad_script_get_num(ctx, "sum")) - (double)(10.0)) <= (double)(EPS));
      toad_script_free(ctx);
    }

    it("should match interpreter function call results") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "x = sqrt(144) + floor(3.7) + ceil(2.1);";
      toad_script_run(ctx_interp, script);
      toad_script_run_jit(ctx_jit, script);
      check(fabs((double)(toad_script_get_num(ctx_jit, "x")) - (double)(toad_script_get_num(ctx_interp, "x"))) <= (double)(EPS));
      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for matrix metadata and solve helpers") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "A = [2, 1, 1, 3]; "
                           "shape = matrix.shape(A, 2, 2); "
                           "info = matrix.info(A, 2, 2); "
                           "X = matrix.solve(A, [5, 10], 2, 1); "
                           "result = shape[0] + shape[1] + info.rows + info.cols + X[0] + X[1];";
      check((toad_script_run(ctx_interp, script)) == (0));
      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(12.0)) <= (double)(EPS));
      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for matrix determinant and norm helpers") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "Acol = [1, 0, 5, 2, 1, 6, 3, 4, 0]; "
                           "Arow = [1, 2, 3, 0, 1, 4, 5, 6, 0]; "
                           "Mcol = [1, -4, -2, 5, 3, -6]; "
                           "Mrow = [1, -2, 3, -4, 5, -6]; "
                           "d0 = matrix.det(Acol, 3); "
                           "d1 = matrix.det(Arow, 3, 1); "
                           "nf = round(matrix.norm([1, 2, 3, 4], 2, 2) * 1000); "
                           "nl1 = matrix.norm(Mcol, 2, 3, \"l1\"); "
                           "ninf = matrix.norm(Mrow, 2, 3, \"inf\", 1); "
                           "result = d0 + d1 + nf + nl1 + ninf;";
      check((toad_script_run(ctx_interp, script)) == (0));
      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(5503.0)) <= (double)(EPS));
      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for matrix trace and diagonal helpers") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "Mcol = [1, 3, 5, 2, 4, 6]; "
                           "Mrow = [1, 2, 3, 4, 5, 6]; "
                           "v0 = matrix.diag(Mcol, 3, 2); "
                           "v1 = matrix.diag(Mrow, 3, 2, 1); "
                           "t0 = matrix.trace(Mcol, 3, 2); "
                           "t1 = matrix.trace(Mrow, 3, 2, 1); "
                           "a0 = v0[0]; "
                           "a1 = v0[1]; "
                           "b0 = v1[0]; "
                           "b1 = v1[1]; "
                           "result = t0 + t1 + a0 + a1 + b0 + b1;";
      check((toad_script_run(ctx_interp, script)) == (0));
      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(20.0)) <= (double)(EPS));
      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for matrix transpose helpers") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "Mcol = [1, 4, 2, 5, 3, 6]; "
                           "Mrow = [1, 2, 3, 4, 5, 6]; "
                           "Tcol = matrix.transpose(Mcol, 2, 3); "
                           "Trow = matrix.transpose(Mrow, 2, 3, 1); "
                           "result = Tcol[0] + Tcol[1] + Tcol[2] + Tcol[3] + Tcol[4] + Tcol[5] + "
                           "Trow[0] + Trow[1] + Trow[2] + Trow[3] + Trow[4] + Trow[5];";
      check((toad_script_run(ctx_interp, script)) == (0));
      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(42.0)) <= (double)(EPS));
      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for matrix constructors") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "Z = matrix.zeros(2, 3); "
                           "O = matrix.ones(2, 3, 1); "
                           "F = matrix.full(2, 3, 7); "
                           "A = matrix.full(2, 3, 4, 1); "
                           "zn = vec.len(Z); "
                           "z0 = Z[0]; z5 = Z[5]; "
                           "o0 = O[0]; o5 = O[5]; "
                           "f0 = F[0]; f5 = F[5]; "
                           "a0 = A[0]; a5 = A[5]; "
                           "result = zn + z0 + z5 + o0 + o5 + f0 + f5 + a0 + a5;";
      check((toad_script_run(ctx_interp, script)) == (0));
      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(30.0)) <= (double)(EPS));
      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for elementwise matrix helpers") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "A = [1, 2, 3, 4]; "
                           "B = [10, 20, 30, 40]; "
                           "S = matrix.add(A, B, 2, 2); "
                           "D = matrix.sub(B, A, 2, 2, 1); "
                           "H = matrix.hadamard(A, B, 2, 2); "
                           "C = matrix.scale(A, 2, 2, 2); "
                           "result = S[0] + S[3] + D[1] + H[2] + C[3];";
      check((toad_script_run(ctx_interp, script)) == (0));
      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(171.0)) <= (double)(EPS));
      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for matrix reduce helpers") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "Mcol = [1, 4, 2, 5, 3, 6]; "
                           "Mrow = [1, 2, 3, 4, 5, 6]; "
                           "cs = matrix.sum(Mcol, 2, 3, \"col\"); "
                           "rs = matrix.sum(Mrow, 2, 3, 1, 1); "
                           "cm = matrix.mean(Mrow, 2, 3, 0, 1); "
                           "rmax = matrix.max(Mrow, 2, 3, \"row\", 1); "
                           "cmin = matrix.min(Mrow, 2, 3, 0, 1); "
                           "total = matrix.sum(Mcol, 2, 3); "
                           "avg = matrix.mean(Mcol, 2, 3); "
                           "mn = matrix.min(Mcol, 2, 3); "
                           "mx = matrix.max(Mcol, 2, 3); "
                           "cs0 = cs[0]; cs2 = cs[2]; "
                           "rs0 = rs[0]; rs1 = rs[1]; "
                           "cm0 = cm[0]; cm2 = cm[2]; "
                           "rm0 = rmax[0]; rm1 = rmax[1]; "
                           "cmin0 = cmin[0]; cmin2 = cmin[2]; "
                           "result = total + avg + mn + mx + cs0 + cs2 + rs0 + rs1 + "
                           "cm0 + cm2 + rm0 + rm1 + cmin0 + cmin2;";
      check((toad_script_run(ctx_interp, script)) == (0));
      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(86.5)) <= (double)(EPS));
      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for matrix row and column helpers") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "Mcol = [1, 4, 2, 5, 3, 6]; "
                           "Mrow = [1, 2, 3, 4, 5, 6]; "
                           "r = matrix.row(Mcol, 2, 3, 1); "
                           "c = matrix.col(Mrow, 2, 3, 2, 1); "
                           "result = r[0] + r[1] + r[2] + c[0] + c[1];";
      check((toad_script_run(ctx_interp, script)) == (0));
      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(24.0)) <= (double)(EPS));
      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for extended matrix helpers") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "M = [1, 2, 3, 4, 5, 6]; "
                           "S = matrix.slice(M, 2, 3, 0, 2, 1, 2); "
                           "E = matrix.eye_like(M, 2, 3); "
                           "O = matrix.outer([1, 2], [10, 20, 30]); "
                           "AR = matrix.add_row(M, [10, 20, 30], 2, 3); "
                           "MC = matrix.mul_col(M, [2, 3], 2, 3); "
                           "result = S[0] + S[3] + E[0] + E[3] + O[5] + AR[4] + MC[1] + "
                           "matrix.dot([1, 2, 3], [4, 5, 6]);";
      check((toad_script_run(ctx_interp, script)) == (0));
      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(144.0)) <= (double)(EPS));
      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for matrix stats linalg and distributions") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "M = [1, 4, 2, 5, 3, 6]; "
                           "cv = mat_var(M, 2, 3, \"col\"); "
                           "QR = linalg.qr([1, 0, 0, 1], 2, 2); "
                           "Q = QR[0]; R = QR[1]; "
                           "P = linalg.pinv([1, 0, 0, 1], 2, 2); "
                           "X = linalg.lstsq([1, 0, 0, 1], [7, 9], 2, 2); "
                           "SV = linalg.svd([3, 0, 0, 4], 2, 2); "
                           "T = stats.t_test_1samp([1, 2, 3, 4], 2.5); "
                           "mv = round(mat_var(M, 2, 3) * 1000); "
                           "mx = matrix.argmax(M, 2, 3); "
                           "cv0 = round(cv[0] * 1000); "
                           "q0 = Q[0]; r3 = R[3]; p0 = P[0]; x0 = X[0]; x1 = X[1]; "
                           "sv0 = SV[0]; sv1 = SV[1]; nc = round(stats.normal_cdf(0) * 1000); "
                           "tdf = T.df; "
                           "result = mv + mx + cv0 + q0 + r3 + p0 + x0 + x1 + sv0 + sv1 + nc + tdf;";
      check((toad_script_run(ctx_interp, script)) == (0));
      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "mv")) - (double)(toad_script_get_num(ctx_interp, "mv"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "mx")) - (double)(toad_script_get_num(ctx_interp, "mx"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "cv0")) - (double)(toad_script_get_num(ctx_interp, "cv0"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "q0")) - (double)(toad_script_get_num(ctx_interp, "q0"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "r3")) - (double)(toad_script_get_num(ctx_interp, "r3"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "p0")) - (double)(toad_script_get_num(ctx_interp, "p0"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "x0")) - (double)(toad_script_get_num(ctx_interp, "x0"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "x1")) - (double)(toad_script_get_num(ctx_interp, "x1"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "sv0")) - (double)(toad_script_get_num(ctx_interp, "sv0"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "sv1")) - (double)(toad_script_get_num(ctx_interp, "sv1"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "nc")) - (double)(toad_script_get_num(ctx_interp, "nc"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "tdf")) - (double)(toad_script_get_num(ctx_interp, "tdf"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(5701.0)) <= (double)(EPS));
      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for extended linear algebra helpers") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "A = [4, 2, 2, 3]; "
                           "LU = linalg.lu(A, 2); "
                           "L = LU[0]; U = LU[1]; P = LU[2]; "
                           "X = linalg.lu_solve(A, [8, 8], 2, 1); "
                           "C = linalg.solve_cholesky(A, [8, 8], 2, 1); "
                           "E = linalg.eigh([2, 1, 1, 2], 2); "
                           "S = linalg.svd([1, 0, 0, 0, 2, 0], 3, 2); "
                           "SL = matrix.slogdet(A, 2); "
                           "RLU = linalg.lu([0, 1, 2, 3], 2, 1); "
                           "RP = RLU[2]; "
                           "RX = linalg.lu_solve([0, 1, 2, 3], [1, 5], 2, 1, 1); "
                           "result = L[0] + L[1] + U[0] + U[3] + P[0] + P[1] + "
                           "X[0] + X[1] + C[0] + C[1] + matrix.rank(A, 2, 2) + "
                           "matrix.rank([1, 2, 2, 4], 2, 2) + matrix.cond([2, 0, 0, 4], 2, 2) + "
                           "E[0] + E[1] + S[0] + S[1] + linalg.det_lu(A, 2) + SL[0] + "
                           "round(SL[1] * 1000) + RP[0] + RP[1] + RX[0] + RX[1];";
      check((toad_script_run(ctx_interp, script)) == (0));
      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(2117.5)) <= (double)(EPS));
      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for table helpers") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "rows = list(map{id:1, group:\"a\", value:10}, "
                           "map{id:2, group:\"a\", value:20}, map{id:3, group:\"b\", value:5}); "
                           "right = list(map{id:1, name:\"one\"}, map{id:3, name:\"three\"}); "
                           "function keep_big(row) { return row.value > 9; } "
                           "sel = table.select(rows, \"id\", \"value\"); "
                           "flt = table.filter(rows, \"keep_big\"); "
                           "grp = table.groupby(rows, \"group\", \"value\", \"mean\"); "
                           "joined = table.join(rows, right, \"id\"); "
                           "result = sel.length() + sel[0].value + flt.length() + grp.a.value + "
                           "grp.b.value + joined.length() + joined[1].id;";
      check((toad_script_run(ctx_interp, script)) == (0));
      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(40.0)) <= (double)(EPS));
      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

  }

  describe("unsupported nodes") {

    it("should match interpreter for string literal assignments") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "x = \"text\"; result = x.length;";
      check((toad_script_run(ctx_interp, script)) == (0));
      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check(strcmp((toad_script_get_str(ctx_jit, "x")), (toad_script_get_str(ctx_interp, "x"))) == 0);
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for template string assignments") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "name = \"Ada\"; x = `Hi ${name} ${40 + 2}`; result = x.length;";
      check((toad_script_run(ctx_interp, script)) == (0));
      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check(strcmp((toad_script_get_str(ctx_jit, "x")), (toad_script_get_str(ctx_interp, "x"))) == 0);
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("evaluates nested template interpolation with braces inside strings") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "name = \"Ada\"; x = `${`Hi ${name}`} ${\"}\"} \\${label}`;";
      check((toad_script_run(ctx_interp, script)) == (0));
      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check_equal(toad_script_get_str(ctx_interp, "x"), "Hi Ada } \\${label}");
      check_equal(toad_script_get_str(ctx_jit, "x"), "Hi Ada } \\${label}");
      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("allows an ordinary map variable and preserves the built-in map namespace") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script =
          "namespace_size = map.size(map{item: 1});"
          "var map = map{a: 1, b: 2};"
          "value_size = map.size();";
      check((toad_script_run(ctx_interp, script)) == (0));
      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check((toad_script_get_num(ctx_interp, "namespace_size")) == (1.0));
      check((toad_script_get_num(ctx_jit, "namespace_size")) == (1.0));
      check((toad_script_get_num(ctx_interp, "value_size")) == (2.0));
      check((toad_script_get_num(ctx_jit, "value_size")) == (2.0));
      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for dynamic variable value copies") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "x = \"text\"; y = x; result = y.length;";
      check((toad_script_run(ctx_interp, script)) == (0));
      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check(strcmp((toad_script_get_str(ctx_jit, "y")), (toad_script_get_str(ctx_interp, "y"))) == 0);
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for map literal assignments") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "m = map {a: 2, b: 3}; result = m.a * 10 + m.b;";
      check((toad_script_run(ctx_interp, script)) == (0));
      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for array destructuring with rest") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "[a, null, ...rest] = [10, 20, 30, 40];"
                           "result = a + rest[0] + rest[1];";
      check((toad_script_run(ctx_interp, script)) == (0));
      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(80.0)) <= (double)(EPS));
      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for map destructuring with rest") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "m = map {a: 1, b: 2, c: 3};"
                           "map {a, ...rest} = m;"
                           "result = a * 10 + rest.b + rest.c;";
      check((toad_script_run(ctx_interp, script)) == (0));
      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(15.0)) <= (double)(EPS));
      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for function expressions with closures") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "base = 40; add = (x) => base + x; result = add(2);";
      check((toad_script_run(ctx_interp, script)) == (0));
      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(42.0)) <= (double)(EPS));
      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for arrow functions as first-class values") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "function apply(f, x) { return f(x); }"
                           "block = (x) => { y = x * x; return y + 1; };"
                           "result = apply(x => x * 3, 7) + block(5);";
      check((toad_script_run(ctx_interp, script)) == (0));
      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(47.0)) <= (double)(EPS));
      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for function calls with value arguments") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "function add([a, b]) { a + b }; result = add([20, 22]);";
      check((toad_script_run(ctx_interp, script)) == (0));
      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(42.0)) <= (double)(EPS));
      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for destructured function parameters") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "function score(prefix, [a, b, ...rest], map {bonus: extra}) {"
                           "  return prefix + a + b + rest[0] + extra;"
                           "}"
                           "result = score(1, [10, 20, 9], map {bonus: 2});";
      check((toad_script_run(ctx_interp, script)) == (0));
      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(42.0)) <= (double)(EPS));
      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for destructured arrow parameters") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "combine = ([a, b], map {x: y}) => a + b + y;"
                           "result = combine([10, 20], map {x: 12});";
      check((toad_script_run(ctx_interp, script)) == (0));
      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(42.0)) <= (double)(EPS));
      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for spread call arguments") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "function sum(a, b, c) { a + b + c }; args = [10, 20, 12]; result = sum(...args);";
      check((toad_script_run(ctx_interp, script)) == (0));
      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(42.0)) <= (double)(EPS));
      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for try catch throw") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "result = try { throw 40; } catch(e) { e + 2; }; check = result;";
      check((toad_script_run(ctx_interp, script)) == (0));
      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "check")) - (double)(toad_script_get_num(ctx_interp, "check"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "check")) - (double)(42.0)) <= (double)(EPS));
      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for structured thrown values") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "msg = try { throw \"bad\"; } catch(e) { typeof(e); };"
                           "result = try { throw map {code: 40}; } catch(err) { err.code + 2; };";
      check((toad_script_run(ctx_interp, script)) == (0));
      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check(strcmp((toad_script_get_str(ctx_jit, "msg")), (toad_script_get_str(ctx_interp, "msg"))) == 0);
      check(strcmp((toad_script_get_str(ctx_jit, "msg")), ("string")) == 0);
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(42.0)) <= (double)(EPS));
      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for caught runtime errors") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "missing = try { no_such_fn(1); } catch(e) { typeof(e); };"
                           "member = try { x = 1; x.length; } catch(e) { typeof(e); };"
                           "result = (missing == \"string\") * 10 + (member == \"string\");";
      check((toad_script_run(ctx_interp, script)) == (0));
      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(11.0)) <= (double)(EPS));
      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }
  }

  /* ===== Phase 6: Vector indexing tests ===== */

  describe("vector indexing") {

    it("should access vector elements by index") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      double data[] = {10.0, 20.0, 30.0, 40.0, 50.0};
      toad_script_bind_vec(ctx, "v", data, 5);
      check((toad_script_run_jit(ctx, "a = v[0]; b = v[2]; c = v[4];")) == (0));
      check(fabs((double)(toad_script_get_num(ctx, "a")) - (double)(10.0)) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx, "b")) - (double)(30.0)) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx, "c")) - (double)(50.0)) <= (double)(EPS));
      toad_script_free(ctx);
    }

    it("should access vector in a loop") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      double data[] = {1.0, 2.0, 3.0, 4.0, 5.0};
      toad_script_bind_vec(ctx, "arr", data, 5);
      check((toad_script_run_jit(ctx, "sum = 0; for (i = 0; i < 5; i += 1) { sum += arr[i]; }")) == (0));
      check(fabs((double)(toad_script_get_num(ctx, "sum")) - (double)(15.0)) <= (double)(EPS));
      toad_script_free(ctx);
    }

    it("should match interpreter vector indexing") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      double data[] = {2.0, 4.0, 6.0, 8.0};
      toad_script_bind_vec(ctx_interp, "v", data, 4);
      toad_script_bind_vec(ctx_jit, "v", data, 4);
      const char *script = "sum = 0; for (i = 0; i < 4; i += 1) { sum += v[i]; }";
      toad_script_run(ctx_interp, script);
      toad_script_run_jit(ctx_jit, script);
      check(fabs((double)(toad_script_get_num(ctx_jit, "sum")) - (double)(toad_script_get_num(ctx_interp, "sum"))) <= (double)(EPS));
      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for non-variable array indexing") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "result = ([10, 20, 30])[1];";
      check((toad_script_run(ctx_interp, script)) == (0));
      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }
  }

  /* ===== Phase 6: User-defined function tests ===== */

}
