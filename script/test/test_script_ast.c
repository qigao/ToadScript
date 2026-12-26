#include "../src/internal.h"
#include "tinytest.h"
#include <toad/script.h>
#include <toad/engine.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

#define EPS 1e-9

static toad_value_t native_string_value(size_t arg_count, toad_value_t *args,
                                          toad_env_t *env, void *user_data) {
  (void)arg_count;
  (void)args;
  (void)env;
  return toad_val_str(vstr_from_cstr((const char *)user_data));
}

typedef struct {
  int calls;
  size_t count;
  toad_value_t answer;
} declared_reply_t;

static toad_value_t declared_reply(size_t count, toad_value_t *args,
                                   toad_env_t *env, void *user_data) {
  (void)args;
  (void)env;
  declared_reply_t *reply = user_data;
  ++reply->calls;
  reply->count = count;
  return toad_value_retain(reply->answer);
}

static toad_value_t call_arena_bytes(size_t argc, toad_value_t *args,
                                     toad_env_t *env, void *data) {
  (void)argc;
  (void)args;
  (void)data;
  return toad_val_num((double)mem_pool_total_used(&env->arena));
}

spec("toad_script_ast") {

  describe("Lexical bindings") {
    static toad_script_ctx_t *ctx;
    before_each() {
      ctx = toad_script_init(TOAD_SCRIPT_INIT_BARE);
      check_not_null(ctx);
    }
    after_each() { toad_script_free(ctx); }

    it("runs cleanup on every completion and lets a final return or throw win") {
      check_equal(toad_script_run(ctx,
          "trace=0; function f(n){try {trace+=1;if(n==1){return 3;}throw n;}"
          "catch(e){trace+=10;return e;}finally{trace+=100;if(n==4){return 7;}}}"
          "a=f(1); b=f(2); c=f(4); code=0;"
          "try{try{throw 8;}finally{throw 9;}}catch(e){code=e;}"), 0);
      check_equal(toad_script_get_num(ctx,"a"), 3.0);
      check_equal(toad_script_get_num(ctx,"b"), 2.0);
      check_equal(toad_script_get_num(ctx,"c"), 7.0);
      check_equal(toad_script_get_num(ctx,"code"), 9.0);
      check_equal(toad_script_get_num(ctx,"trace"), 323.0);
    }

    it("preserves values across cleanup writes and executes cleanup on loop exits") {
      check_equal(toad_script_run(ctx,
          "n=0;for(i=0;i<5;i+=1){try{if(i<2){continue;}break;}finally{n+=1;}}"
          "function get(){var v=map{a:42};try{return v;}finally{v=map{a:0};}}"
          "record=get(); value=record.a; error=0;"
          "try{try{throw map{code:7};}finally{n+=1;}}catch(e){error=e.code;}"), 0);
      check_equal(toad_script_get_num(ctx,"n"), 4.0);
      check_equal(toad_script_get_num(ctx,"value"), 42.0);
      check_equal(toad_script_get_num(ctx,"error"), 7.0);
      check_equal(toad_script_run(ctx, "try { n=1; }"), -1);
    }

    it("accepts integer values in number fields without rounding int64") {
      check_equal(toad_script_run(ctx,
          "class Point {x:number; static y:number; constructor(n){this.x=n;}}"
          "let p=new Point(3);Point.y=4;sum=p.x+Point.y;"
          "p.x=9007199254740993; exact=p.x-9007199254740992;"), 0);
      check_equal(toad_script_get_num(ctx,"sum"), 7.0);
      check_equal(toad_script_get_num(ctx,"exact"), 1.0);
    }

    it("shadows lexical names and keeps var in the nearest function") {
      check_equal(toad_script_run(ctx,
          "let x=1; var y=7; local=0;"
          "function scope(){if(true){var y=42;let x=2;local=x;}return y;}"
          "value=scope(); after=x+y;"), 0);
      check_equal(toad_script_get_num(ctx,"value"), 42.0);
      check_equal(toad_script_get_num(ctx,"after"), 8.0);
      check_equal(toad_script_get_num(ctx,"local"), 2.0);
    }

    it("reports unknown names at execution and rejects duplicate declarations at compile time") {
      check_equal(toad_script_compile_ast(ctx,"answer=from_host+1;"), 0);
      check_equal(toad_script_exec_ast(ctx), -1);
      check_contains(toad_script_get_error(ctx),"Undefined variable 'from_host'");
      toad_script_bind_num(ctx,"from_host",41);
      check_equal(toad_script_exec_ast(ctx), 0);
      check_equal(toad_script_get_num(ctx,"answer"), 42.0);
      check_equal(toad_script_compile_ast(ctx,"let n=1;const n=2;"), -1);
      check_contains(toad_script_get_error(ctx),"Duplicate declaration");
      check_equal(toad_script_compile_ast(ctx,"const a=1; const a=1;"), -1);
      check_equal(toad_script_compile_ast(ctx,"var w=1; let w=2;"), -1);
      check_equal(toad_script_compile_ast(ctx,"let [x,x]=[1,2];"), -1);
    }

    it("reserves block names before initialization including through closures") {
      check_equal(toad_script_run(ctx, "var a=1; if(true){x=a;let a=2;}"), -1);
      check_contains(toad_script_get_error(ctx),"before initialization");
      check_equal(toad_script_run(ctx, "let b=b;"), -1);
      check_contains(toad_script_get_error(ctx),"before initialization");
      check_equal(toad_script_run(ctx, "let c; isEmpty=is_null(c);"), 0);
      check_equal(toad_script_get_num(ctx,"isEmpty"), 1.0);
      check_equal(toad_script_run(ctx,
          "saved=null; if(true){let read=()=>n;let n=42;saved=read;} result=saved();"), 0);
      check_equal(toad_script_get_num(ctx,"result"), 42.0);
    }

    it("initializes declaration lists in order with one lexical lifetime per binding") {
      int rc = toad_script_run(ctx,
          "let trace=0;function read(n:number){trace=trace*10+n;return n;}"
          "let a:number=read(1),b:number=read(a+1),unset:string,fn=()=>last,last=39;"
          "const [left,right]=[a,b],{amount:extra}={amount:last},answer=fn()+left+right;"
          "function locals(){let before=y==null;var x=40,y=x+2,x=y;return before?x:0;}"
          "sum=answer;field=extra;hoisted=locals();empty=unset==null;order=trace;"
          "try{const m=read(3),n=read(4);n=7;}catch(err){readonlyError=err;}"
          "function fail(){throw 42;}try{let x=read(5),y=fail(),z=read(6);}catch(err){failure=err;}"
          "done=trace;");
      if (rc) fprintf(stderr, "Declaration list: %s\n", toad_script_get_error(ctx));
      check_equal(rc, 0);
      check_equal(toad_script_get_num(ctx, "sum"), 42.0);
      check_equal(toad_script_get_num(ctx, "field"), 39.0);
      check_equal(toad_script_get_num(ctx, "hoisted"), 42.0);
      check_equal(toad_script_get_num(ctx, "empty"), 1.0);
      check_equal(toad_script_get_num(ctx, "order"), 12.0);
      check_equal(toad_script_get_num(ctx, "done"), 12345.0);
      check_equal(toad_script_get_num(ctx, "failure"), 42.0);
      check_contains(toad_script_get_str(ctx, "readonlyError"), "constant");
    }

    it("preserves all for bindings across continue, closures and destructuring") {
      int rc = toad_script_run_jit(ctx,
          "let i=90,j=9,fs=list(),steps=0;"
          "for(let i:number=0,j:number=i+1;i<3;i++,j+=2){fs.push(()=>10*i+j);if(i==1)continue;steps++;}"
          "a=fs[0]();b=fs[1]();c=fs[2]();outside=i+j;"
          "let sum=0;for(let [x,y]=[1,2],z=3;x<=3;x++,y+=z){sum+=x+y;}"
          "let r=0;for(var q=0,w=2;q<2;++q,w*=2){r+=w;}after=q+w;"
          "let k=0,m=0;for(k=1,m=2;k<4;k++,m+=2)r+=m;"
          "scoped=0;for(const x=40,y=2;true;){scoped=x+y;break;}");
      if (rc) fprintf(stderr, "Loop bindings: %s\n", toad_script_get_error(ctx));
      check_equal(rc, 0);
      check_equal(toad_script_get_num(ctx, "a"), 1.0);
      check_equal(toad_script_get_num(ctx, "b"), 13.0);
      check_equal(toad_script_get_num(ctx, "c"), 25.0);
      check_equal(toad_script_get_num(ctx, "steps"), 2.0);
      check_equal(toad_script_get_num(ctx, "outside"), 99.0);
      check_equal(toad_script_get_num(ctx, "sum"), 21.0);
      check_equal(toad_script_get_num(ctx, "after"), 10.0);
      check_equal(toad_script_get_num(ctx, "r"), 18.0);
      check_equal(toad_script_get_num(ctx, "scoped"), 42.0);
    }

    it("splits loop bindings when the first closure escapes after several iterations") {
      int rc = toad_script_run(ctx,
          "let readers=list();"
          "for(let i=0,j=10;i<6;i++,j+=2){"
          " if(i<2)continue;"
          " if(i===2||i===4)readers.push(()=>i*10+j);"
          " if(i===4)j++;"
          "}"
          "first=readers[0]();second=readers[1]();"
          "function* steps(){"
          " for(let i=0,j=20;i<6;i++,j++){if(i===2)yield 0;if(i>3)yield ()=>i+j;}"
          "}"
          "let it=steps();it.next();let f=it.next().value,g=it.next().value;it.next();"
          "left=f();right=g();");
      if (rc) fprintf(stderr, "Late captures: %s\n", toad_script_get_error(ctx));
      check_equal(rc, 0);
      check_equal(toad_script_get_num(ctx, "first"), 34.0);
      check_equal(toad_script_get_num(ctx, "second"), 59.0);
      check_equal(toad_script_get_num(ctx, "left"), 28.0);
      check_equal(toad_script_get_num(ctx, "right"), 30.0);
    }

    it("separates captured initializer variables from first-iteration writes") {
      int rc = toad_script_run(ctx,
          "let before:any,after:any;"
          "for(let i=40,read=()=>i;i<41;i++){before=read;i++;after=()=>i;}"
          "initial=before();changed=after();"
          "function* g(){for(let i=yield 0,get=()=>i;i<41;i++){i++;yield get();}}"
          "let it=g();it.next();suspended=it.next(40).value;it.return(0);"
          "let shared:any;for(var x=40,read=()=>x;x<41;x++){shared=read;}finalValue=shared();");
      if (rc) fprintf(stderr, "Loop captures: %s\n", toad_script_get_error(ctx));
      check_equal(rc, 0);
      check_equal(toad_script_get_num(ctx, "initial"), 40.0);
      check_equal(toad_script_get_num(ctx, "changed"), 41.0);
      check_equal(toad_script_get_num(ctx, "suspended"), 40.0);
      check_equal(toad_script_get_num(ctx, "finalValue"), 41.0);
    }

    it("resumes each initializer and update in order without repeating earlier writes") {
      int rc = toad_script_run(ctx,
          "let log=0,fs=list(),closed=0;"
          "function* g(){try{for(let i=yield 1,j=yield 2;i<2;log++,i+=yield 3,j+=yield 4){"
          "fs.push(()=>i+j);yield i+j;continue;}}finally{closed++;}}"
          "let it=g();a=it.next().value;b=it.next(0).value;c=it.next(40).value;"
          "d=it.next().value;one=log;f=it.next(1).value;two=log;h=it.next(1).value;"
          "it.return(0);old=fs[0]();recent=fs[1]();"
          "it=g();it.next();it.return(0);");
      if (rc) fprintf(stderr, "Suspended declarations: %s\n", toad_script_get_error(ctx));
      check_equal(rc, 0);
      check_equal(toad_script_get_num(ctx, "a"), 1.0);
      check_equal(toad_script_get_num(ctx, "b"), 2.0);
      check_equal(toad_script_get_num(ctx, "c"), 40.0);
      check_equal(toad_script_get_num(ctx, "d"), 3.0);
      check_equal(toad_script_get_num(ctx, "f"), 4.0);
      check_equal(toad_script_get_num(ctx, "h"), 42.0);
      check_equal(toad_script_get_num(ctx, "one"), 1.0);
      check_equal(toad_script_get_num(ctx, "two"), 1.0);
      check_equal(toad_script_get_num(ctx, "old"), 40.0);
      check_equal(toad_script_get_num(ctx, "recent"), 42.0);
      check_equal(toad_script_get_num(ctx, "closed"), 2.0);
    }

    it("checks every declared name and rejects incomplete declaration and update lists") {
      const char *invalid[] = {
        "let x=1,x=2;", "const x=1,y;", "let x=1,;", "let x=1,y:string=x;",
        "let a=1,{k:a}={k:2};", "var a=1,b=2;let b=3;",
        "for(let i=0,i=1;i<2;i++){}", "for(let i=1,[i]=[2];i<3;i++){}",
        "for(let i=0,j:number='bad';i<1;i++){}", "for(let i=1,j=2;i<3;i++,){}",
        "for(let i=0,j:number=1;i<1;i++,j='bad'){}", "for(let a=0,;a<1;a++){}"
      };
      for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
        int rc = toad_script_compile_ast(ctx, invalid[i]);
        if (rc == 0) fprintf(stderr, "Unexpectedly accepted %s\n", invalid[i]);
        check_equal(rc, -1);
      }
      check_equal(toad_script_run(ctx, "let y=42;{let x=y,y=1;}"), -1);
      check_contains(toad_script_get_error(ctx), "before initialization");
      check_equal(toad_script_run(ctx, "let z=42;for(let x=z,z=2;x<1;x++){}"), -1);
      check_contains(toad_script_get_error(ctx), "before initialization");
    }

    it("creates a fresh capture for each let iteration including continue") {
      check_equal(toad_script_run(ctx,
          "i=99; fs=list();"
          "for(let i=0;i<3;i+=1){fs.push(()=>i);continue;}"
          "a=fs[0]; b=fs[1]; c=fs[2]; digits=100*a()+10*b()+c();"), 0);
      check_equal(toad_script_get_num(ctx,"digits"), 12.0);
      check_equal(toad_script_get_num(ctx,"i"), 99.0);
    }

    it("iterates values with for of and protects per-iteration const bindings") {
      check_equal(toad_script_run(ctx,
          "s=0; v=22; fs=list(); errors=0;"
          "for(const v of list(1,2,3)){s+=v;fs.push(()=>v);try{v=0;}catch{errors+=1;}}"
          "a=fs[0]; b=fs[2]; result=a()*10+b();"
          "for(let v of map{x:15,y:21}){s+=v;}"), 0);
      check_equal(toad_script_get_num(ctx,"s"), 42.0);
      check_equal(toad_script_get_num(ctx,"v"), 22.0);
      check_equal(toad_script_get_num(ctx,"result"), 13.0);
      check_equal(toad_script_get_num(ctx,"errors"), 3.0);
    }

    it("preserves mixed literal types and exact integers, including list destructuring") {
      check_equal(toad_script_run(ctx,
          "xs=[1,\"x\",null,true,9007199254740993];"
          "let [first,text,...rest]=xs;"
          "ok=text===\"x\" && rest[0]===null && rest[1]===true;"
          "last=xs[4]-9007199254740992; n=xs.length;"), 0);
      check_equal(toad_script_get_num(ctx,"ok"), 1.0);
      check_equal(toad_script_get_num(ctx,"last"), 1.0);
      check_equal(toad_script_get_num(ctx,"n"), 5.0);
    }

    it("updates the selected index once and detaches numeric aliases on write") {
      check_equal(toad_script_run(ctx,
          "xs=[10,20];copy=xs;i=0;old=xs[i++]++;xs[1]+=2;"
          "sum=xs[0]+xs[1]; unchanged=copy[0]+copy[1];"
          "xs[1]=\"changed\"; xs[1]+=\"!\"; changed=xs[1]===\"changed!\";"
          "bag=map{}; key=\"a\"; bag[key]=4; bag[key]*=3; count=bag.a;"), 0);
      check_equal(toad_script_get_num(ctx,"old"), 10.0);
      check_equal(toad_script_get_num(ctx,"i"), 1.0);
      check_equal(toad_script_get_num(ctx,"sum"), 33.0);
      check_equal(toad_script_get_num(ctx,"unchanged"), 30.0);
      check_equal(toad_script_get_num(ctx,"count"), 12.0);
      check_equal(toad_script_get_num(ctx,"changed"), 1.0);
    }

    it("fails index writes before side effects and after receiver replacement") {
      check_equal(toad_script_run(ctx,
          "xs=[1,2]; hits=0; errors=0; const fixed=[3];"
          "try{xs[2]=(hits+=1);}catch{errors+=1;}"
          "try{fixed[0]=(hits+=1);}catch{errors+=1;}"
          "function replace(){xs=[42];return 0;}"
          "try{xs[0]=replace();}catch{errors+=1;} kept=xs[0];"), 0);
      check_equal(toad_script_get_num(ctx,"hits"), 0.0);
      check_equal(toad_script_get_num(ctx,"errors"), 3.0);
      check_equal(toad_script_get_num(ctx,"kept"), 42.0);
    }

    it("short circuits optional accesses, calls and indices including their arguments") {
      check_equal(toad_script_run(ctx,
          "i=0; obj=map{}; none=undefined; "
          "a=obj?.missing ?? 1; b=none?.field.other[i++] ?? 2;"
          "c=none?.[i++] ?? 3; d=none?.(i++) ?? 4; e1=none?.f(i++) ?? 5;"
          "add=x=>y=>x+y; sum=add(20)(22); g=add?.(1)?.(2);"
          "f=obj?.[\"absent\"] ?? 6; total=a+b+c+d+e1+f;"), 0);
      check_equal(toad_script_get_num(ctx,"total"), 21.0);
      check_equal(toad_script_get_num(ctx,"i"), 0.0);
      check_equal(toad_script_get_num(ctx,"sum"), 42.0);
      check_equal(toad_script_get_num(ctx,"g"), 3.0);
    }

    it("distinguishes strict equality and prefix/postfix updates") {
      check_equal(toad_script_run(ctx,
          "i=4;a=i++;b=++i;c=i--;d=--i;code=1000*a+100*b+10*c+d;"
          "equal=(1===1.0) && (true!==1) && (null!==0) && (typeof i===\"int64\");"
          "m=map{x:4}; old=m.x++; changed=m.x;"), 0);
      check_equal(toad_script_get_num(ctx,"code"), 4664.0);
      check_equal(toad_script_get_num(ctx,"equal"), 1.0);
      check_equal(toad_script_get_num(ctx,"old"), 4.0);
      check_equal(toad_script_get_num(ctx,"changed"), 5.0);
    }

    it("reports integer overflow without committing partial assignments") {
      check_equal(toad_script_run(ctx,
          "n=9223372036854775807; minval=-9223372036854775808; caught=0;"
          "try{n++;}catch{caught+=1;}try{minval-=1;}catch{caught+=1;}"
          "try{n*=2;}catch{caught+=1;}try{minval/=-1;}catch{caught+=1;}"
          "rem=minval%-1; diff=n-9223372036854775806;"), 0);
      check_equal(toad_script_get_num(ctx,"caught"), 4.0);
      check_equal(toad_script_get_num(ctx,"rem"), 0.0);
      check_equal(toad_script_get_num(ctx,"diff"), 1.0);
    }

    it("checks annotations, aliases, default arguments, rest and typed arrows") {
      check_equal(toad_script_run(ctx,
          "type Price = number;"
          "function sum(x: Price, y: number=1, ...extra: number[]): number {"
          " let total:Price=x+y;for(const n of extra){total+=n;}return total;}"
          "let twice=(n:number):number=>n*2;"
          "let result:Price=twice(sum(8,9,1,3));"
          "let def:number=sum(41);"), 0);
      check_equal(toad_script_get_num(ctx,"result"), 42.0);
      check_equal(toad_script_get_num(ctx,"def"), 42.0);
    }

    it("checks structural interfaces, record aliases and tuple destructuring") {
      check_equal(toad_script_run(ctx,
          "interface Point { x: number; y: number; label?: string; }"
          "type Pair=[number,string];"
          "let row:Pair=[2,\"ok\"];let [z,tag]=row;"
          "let p:Point={x:17,y:23,extra:1};"
          "function add({x,y}:Point):number{return x+y;}"
          "let r=add(p)+z;"), 0);
      check_equal(toad_script_get_num(ctx,"r"), 42.0);
    }

    it("checks generic substitutions, type constraints and narrowing") {
      check_equal(toad_script_run(ctx,
          "type Box<T>={value:T};function id<T>(x:T):T{return x;}"
          "function width(x:string|number|null):number {"
          " if(x===null){return 0;}if(typeof x===\"string\"){return x.length;}return x;}"
          "let a:Box<number>={value:id<number>(40)};"
          "let b:string=id(\"xy\");let total=width(a.value)+width(b)+width(null);"), 0);
      check_equal(toad_script_get_num(ctx,"total"), 42.0);
    }

    it("rejects clear type errors during compilation before any side effect") {
      static const char *const bad[] = {
        "let x:number=\"not numeric\";",
        "type Id=int64;let x:Id=2.5;",
        "function bad(x:number):string{return x;}",
        "function f(x:number):number{return x;}f(\"x\");",
        "let x=1;x=\"wrong\";",
        "let names:string[]=[\"abc\",1];",
        "interface P {x:number;y:number}let p:P={x:1};",
        "type Foo = Foo;let x:Foo=1;",
        "function id<T>(x:T):T{return x;}let bad:string=id(1);",
        "function id<T>(x:T):T{return x;}id<number>(\"wrong\");",
        "function get<T extends number>(x:T):T{return x;}get(\"x\");",
        "let invalid:DoesNotExist=1;",
        "let err=(x:number):number=>\"x\";",
        "function bad(x:string|null):number{return x.length;}",
        "let pair:[number,string]=[1];",
        "function missing(x:number):number{if(x>0){return 1;}}"
      };
      for (size_t i=0; i<sizeof(bad)/sizeof(bad[0]); ++i) {
        int rc=toad_script_compile_ast(ctx,bad[i]);
        if (rc == 0) fprintf(stderr,"Unexpectedly accepted %s\n",bad[i]);
        check_equal(rc,-1);
        check_contains(toad_script_get_error(ctx),"Type error");
      }
    }

    it("awaits typed async arrows and untyped single-argument arrows") {
      check_equal(toad_script_run(ctx,
          "let inc=async (x:number):Promise<number>=>x+1;"
          "let twice=async n=>n*2;a=await inc(20);r=await twice(a);"),0);
      check_equal(toad_script_get_num(ctx,"r"),42.0);
    }

    it("keeps dynamic contracts after source replacement and rejects invalid host values") {
      toad_script_bind_str(ctx,"external","not a number");
      check_equal(toad_script_run(ctx,"type Price = number; let price:Price=42;"),0);
      check_equal(toad_script_run(ctx,"price=external;"),-1);
      check_contains(toad_script_get_error(ctx),"Type error");
      check_equal(toad_script_get_num(ctx,"price"),42.0);
      check_equal(toad_script_run(ctx,
          "function read(v:number):number{return v;}function unsafe():number{return external;}"),0);
      check_equal(toad_script_run(ctx,"x=read(external);"),-1);
      check_contains(toad_script_get_error(ctx),"Parameter");
      check_equal(toad_script_run(ctx,"x=unsafe();"),-1);
      check_contains(toad_script_get_error(ctx),"Return value");
      check_equal(toad_script_run(ctx,"x=read(41)+1;"),0);
      check_equal(toad_script_get_num(ctx,"x"),42.0);
    }

    it("checks contract writes into arrays and optional fields after program replacement") {
      check_equal(toad_script_run(ctx,
          "interface R{amount:number;note?:string;}"
          "let r:R={amount:42};let values:number[]=[1,2,3];"),0);
      check_equal(toad_script_run(ctx,"values[0]=\"oops\";"),-1);
      check_equal(toad_script_run(ctx,"r.amount=\"oops\";"),-1);
      check_equal(toad_script_run(ctx,"r[\"note\"]=true;"),-1);
      check_equal(toad_script_run(ctx,"r.note=\"ok\";ok=values[0]+r.amount;"),0);
      check_equal(toad_script_get_num(ctx,"ok"),43.0);
    }

    it("keeps the type of captured locals across frame destruction and rebinding") {
      check_equal(toad_script_run(ctx,
          "function make(){let n:number=40;return v=>{n=v;return n;};}"
          "set=make();"),0);
      check_equal(toad_script_run(ctx,"r=set(\"oops\");"),-1);
      check_equal(toad_script_run(ctx,"r=set(42);"),0);
      check_equal(toad_script_get_num(ctx,"r"),42.0);
    }

    it("uses the same captured binding in instance methods, static methods and closures") {
      check_equal(toad_script_run(ctx,
          "function build(start){let n=start;class Count {"
          "  inc(delta){n+=delta;return n;}"
          "  static read(){return n;}"
          "} return {C:Count,current:()=>n};}"
          "let a=build(1);let b=build(20);let A=a.C;let B=b.C;"
          "let counter=new A();first=counter.inc(3);second=A.read();other=B.read();"
          "function call(n){return counter.inc(1);}third=call(999);shared=a.current();"), 0);
      check_equal(toad_script_get_num(ctx,"first"), 4.0);
      check_equal(toad_script_get_num(ctx,"second"), 4.0);
      check_equal(toad_script_get_num(ctx,"other"), 20.0);
      check_equal(toad_script_get_num(ctx,"third"), 5.0);
      check_equal(toad_script_get_num(ctx,"shared"), 5.0);
    }

    it("retains a receiver captured by an escaped arrow and isolates parameter names") {
      check_equal(toad_script_run(ctx,
          "let offset=7; class Counter {value:number;"
          "constructor(value){this.value=value;}"
          "callback(offset){return (delta)=>{this.value+=delta+offset;return this.value;};}}"
          "let c=new Counter(2);let next=c.callback(1);a=next(3);"), 0);
      check_equal(toad_script_run(ctx, "b=next(4);inside=c.value;globalValue=offset;"), 0);
      check_equal(toad_script_get_num(ctx,"a"), 6.0);
      check_equal(toad_script_get_num(ctx,"b"), 11.0);
      check_equal(toad_script_get_num(ctx,"inside"), 11.0);
      check_equal(toad_script_get_num(ctx,"globalValue"), 7.0);
    }

    it("keeps rest parameters local and checks writes against their element type") {
      check_equal(toad_script_run(ctx,
          "var rest=17;function take(...rest){return rest[1];}"
          "which=take(0,4);saved=rest;"
          "function swap(...values:number[]):number{values[0]=values[1];return values[0];}"
          "result=swap(2,42);"), 0);
      check_equal(toad_script_get_num(ctx,"which"), 4.0);
      check_equal(toad_script_get_num(ctx,"saved"), 17.0);
      check_equal(toad_script_get_num(ctx,"result"), 42.0);
      check_equal(toad_script_run(ctx,
          "function invalid(...values:number[]){values[0]=external;}"
          "external='bad';invalid(0);"), -1);
      check_contains(toad_script_get_error(ctx), "Type error");
    }

    it("shares captured bindings across inline slots, long names and larger frames") {
      check_equal(toad_script_run(ctx,
          "function make(a,b,c,d,e,identifier_longer_than_an_inline_name){"
          "let f=6;let g=7;let h=8;"
          "let next=()=>{a++;e++;identifier_longer_than_an_inline_name++;"
          "return a+b+c+d+e+identifier_longer_than_an_inline_name+f+g+h;};"
          "var i=1;var j=2;var k=3;var l=4;var m=5;var n=6;var o=7;var p=8;"
          "return next;}let step=make(1,2,3,4,5,9);first=step();"), 0);
      check_equal(toad_script_run(ctx, "second=step();"), 0);
      check_equal(toad_script_get_num(ctx, "first"), 48.0);
      check_equal(toad_script_get_num(ctx, "second"), 51.0);
    }

    it("keeps recursive calls and destructured rest parameters independent") {
      check_equal(toad_script_run(ctx,
          "var rest=42;function down(n){let value=n;"
          "if(n==0){return 0;}return down(n-1)+value;}"
          "sum=down(32);function slice({a,...rest}){return rest.b;}"
          "inside=slice({a:1,b:2});outside=rest;"), 0);
      check_equal(toad_script_get_num(ctx, "sum"), 528.0);
      check_equal(toad_script_get_num(ctx, "inside"), 2.0);
      check_equal(toad_script_get_num(ctx, "outside"), 42.0);
    }

    it("agrees on the boolean type for constants, comparisons, logic and instanceof") {
      check_equal(toad_script_run(ctx,
          "class Box {} let box=new Box();"
          "function positive(x:number):boolean{return x>0;}"
          "let a:boolean=1.0<2.0;let b:boolean=!0;"
          "let c:boolean=(2==2)&&('ab'!='c');let d:boolean=box instanceof Box;"
          "let e1:boolean=positive(1);let f:boolean=null==null;"
          "side=0;let short:boolean=false&&(side=1);"
          "all=a===true&&b===true&&c===true&&d===true&&e1===true&&f===true;"), 0);
      check_equal(toad_script_get_num(ctx, "all"), 1.0);
      check_equal(toad_script_get_num(ctx, "side"), 0.0);
      check_equal(toad_env_get(&ctx->env, "all").type, TOAD_VAL_BOOL);
      check_equal(toad_env_get(&ctx->env, "short").type, TOAD_VAL_BOOL);
    }

    it("expands strings into complete UTF-8 elements and rejects scalar spread") {
      check_equal(toad_script_run(ctx,
          "function join(a,b,c){return a+b+c;}"
          "text=join(...'A\xe4\xb8\xadZ');same=text==='A\xe4\xb8\xadZ';"
          "val=join('a',...['b','c']);letters=val==='abc';"), 0);
      check_equal(toad_script_get_num(ctx, "same"), 1.0);
      check_equal(toad_script_get_num(ctx, "letters"), 1.0);
      check_equal(toad_script_run(ctx, "x=join(...3);"), -1);
      check_contains(toad_script_get_error(ctx), "iterable");
    }

    it("grows numeric vectors and switches to mixed lists without changing aliases") {
      check_equal(toad_script_run(ctx,
          "var numbers=[];for(let i=0;i<512;i++){numbers.push(i);}"
          "var other=numbers;length=numbers.push(512,513,514);"
          "last=numbers.pop();saved=other.length;"
          "numbers.push(9007199254740993,'text',()=>42);"
          "exact=numbers[514]-9007199254740992;word=numbers[515];"
          "var f=numbers.pop();value=f();other[0]=10;own=numbers[0];"
          "let functions=[];for(let j=0;j<3;j++){functions.push(()=>j);}"
          "sum=functions[0]()+functions[1]()+functions[2]();"), 0);
      check_equal(toad_script_get_num(ctx, "length"), 515.0);
      check_equal(toad_script_get_num(ctx, "last"), 514.0);
      check_equal(toad_script_get_num(ctx, "saved"), 512.0);
      check_equal(toad_script_get_num(ctx, "exact"), 1.0);
      check_equal(toad_script_get_num(ctx, "own"), 0.0);
      check_equal(toad_script_get_num(ctx, "value"), 42.0);
      check_equal(toad_script_get_num(ctx, "sum"), 3.0);
      check_equal(strcmp(toad_script_get_str(ctx, "word"),"text"), 0);
    }

    it("preflights push batches, snapshots aliased items and protects fixed shapes") {
      check_equal(toad_script_run(ctx,
          "let xs:number[]=[1,2];let t:[number,string]=[1,'x'];"
          "const locked=[1,2];var errors=0;var mixed=['a','b','c','d'];"
          "total=mixed.push(mixed,mixed[1],mixed);"
          "first=mixed[4].length;second=mixed[6].length;"
          "try{locked.push(3);}catch{errors++;}try{locked.pop();}catch{errors++;}"
          "try{t.pop();}catch{errors++;}"
          "var empty=[];nothing=empty.pop()===null;"),0);
      check_equal(toad_script_run(ctx,
          "var dynamic='bad';try{xs.push(3,dynamic,5);}catch{errors++;}"
          "size=xs.length;last=xs[1];"),0);
      check_equal(toad_script_get_num(ctx,"errors"),4.0);
      check_equal(toad_script_get_num(ctx,"size"),2.0);
      check_equal(toad_script_get_num(ctx,"last"),2.0);
      check_equal(toad_script_get_num(ctx,"total"),7.0);
      check_equal(toad_script_get_num(ctx,"first"),4.0);
      check_equal(toad_script_get_num(ctx,"second"),4.0);
      check_equal(toad_script_get_num(ctx,"nothing"),1.0);
    }

    it("chains array callbacks with indices, reductions, negative bounds and string joins") {
      check_equal(toad_script_run(ctx,
          "let values=[1,2,3,4];let selected=values.map((v,i)=>v+i).filter(v=>v>2);"
          "total=selected.reduce((sum,n)=>sum+n,0);"
          "right=selected.reduceRight((s,n)=>s*10+n);"
          "at=selected.at(-2);missing=selected.at(-9)===null;"
          "text=selected.slice(-3,-1).join('|');"
          "has=selected.includes(5,-2);"
          "mixed=values.map((v,i)=>i===2?'ok':v);word=mixed[2];"
          "yes=values.every(x=>x>0);no=values.some(x=>x<0);"
          "idx=values.findIndex(x=>x>2);found=values.find(x=>x==3);"), 0);
      check_equal(toad_script_get_num(ctx,"total"),15.0);
      check_equal(toad_script_get_num(ctx,"right"),753.0);
      check_equal(toad_script_get_num(ctx,"at"),5.0);
      check_equal(toad_script_get_num(ctx,"missing"),1.0);
      check_equal(toad_script_get_str(ctx,"text"),"3|5");
      check_equal(toad_script_get_str(ctx,"word"),"ok");
      check_equal(toad_script_get_num(ctx,"has"),1.0);
      check_equal(toad_script_get_num(ctx,"yes"),1.0);
      check_equal(toad_script_get_num(ctx,"no"),0.0);
      check_equal(toad_script_get_num(ctx,"idx"),2.0);
      check_equal(toad_script_get_num(ctx,"found"),3.0);
    }

    it("visits a stable snapshot and stops callbacks immediately on short circuit or throw") {
      check_equal(toad_script_run(ctx,
          "var xs=[1,2,3];var count=0;var sum=0;var visited=0;var errors=0;"
          "xs.forEach((n,i,all)=>{xs.push(10);count++;sum+=n+all.length;});"
          "length=xs.length;matched=xs.some(n=>{visited++;return n==2;});"
          "try{xs.map(n=>{if(n==3){throw n;}return n;});}catch(e){errors+=e;}"
          "try{[].reduce((a,b)=>a+b);}catch{errors++;}"
          "empty=[].reduce((a,b)=>a+b,42);"
          "noMatch=[].find(x=>true)===null;first=[1,2,3].findIndex(n=>n>5);"),0);
      check_equal(toad_script_get_num(ctx,"count"),3.0);
      check_equal(toad_script_get_num(ctx,"sum"),15.0);
      check_equal(toad_script_get_num(ctx,"length"),6.0);
      check_equal(toad_script_get_num(ctx,"visited"),2.0);
      check_equal(toad_script_get_num(ctx,"errors"),4.0);
      check_equal(toad_script_get_num(ctx,"empty"),42.0);
      check_equal(toad_script_get_num(ctx,"noMatch"),1.0);
      check_equal(toad_script_get_num(ctx,"first"),-1.0);
    }

    it("accounts for loop budgets and accepts typed callbacks and bound methods") {
      check_equal(toad_script_run(ctx,
          "class Scale {factor:number;constructor(f){this.factor=f;}apply(n){return n*this.factor;}}"
          "let scale=new Scale(3);let data:number[]=[1,2,3];"
          "let result:number[]=data.map(scale.apply);"
          "let more:number[]=data.map((n:number):number=>n+1);"
          "answer=result[1]+more[2];"),0);
      check_equal(toad_script_get_num(ctx,"answer"),10.0);
      ctx->env.max_loop_iterations=2;
      check_equal(toad_script_run(ctx,"data.map(x=>x);"),-1);
      check_contains(toad_script_get_error(ctx),"Loop iteration limit");
    }

    it("infers mapped array elements and checks callback and accumulator types") {
      const char *bad[] = {
          "let xs:number[]=[1,2];let x:string[]=xs.map(n=>n+1);",
          "let xs:number[]=[1,2];xs.map((v:string)=>v);",
          "let x:number=[1,2].join();",
          "let x:number[]=[1,2].filter(4);",
          "let x:number=[1,2].reduce((sum,x)=>'bad',0);",
          "let x:number=[1,2].find(n=>n>4);",
          "let x=[1,2].slice('bad');",
          "let x=[1,2].map((a,b,c,d)=>a);"};
      for (size_t i=0; i<sizeof(bad)/sizeof(bad[0]); ++i) {
        check_null(toad_script_compile(ctx,bad[i]));
        check_contains(toad_script_get_error(ctx),"Type error");
      }
      check_equal(toad_script_run(ctx,
          "let xs:number[]=[1,2,3];let text:string[]=xs.map(n=>'#'+n);"
          "let value:number=xs.find(n=>n>8)??42;"),0);
      check_equal(toad_script_get_num(ctx,"value"),42.0);
    }

    it("suspends generators lazily and keeps their frames across new programs") {
      check_equal(toad_script_run(ctx,
          "runs=0;function* count(n){for(let i=0;i<n;i++){runs++;yield i;}return 42;}"
          "it=count(3); before=runs; alias=it; first=it.next(); a=first.value; ready=!first.done;"),0);
      check_equal(toad_script_get_num(ctx,"before"),0.0);
      check_equal(toad_script_get_num(ctx,"runs"),1.0);
      check_equal(toad_script_get_num(ctx,"a"),0.0);
      check_equal(toad_script_get_num(ctx,"ready"),1.0);
      check_equal(toad_script_run_jit(ctx,
          "function* count(n){yield 100;}b=alias.next().value;c=it.next().value;"
          "last=it.next();answer=last.value;finished=last.done;exhausted=it.next().done;"
          "later=count(0).next().value;"),0);
      check_equal(toad_script_get_num(ctx,"runs"),3.0);
      check_equal(toad_script_get_num(ctx,"b"),1.0);
      check_equal(toad_script_get_num(ctx,"c"),2.0);
      check_equal(toad_script_get_num(ctx,"answer"),42.0);
      check_equal(toad_script_get_num(ctx,"finished"),1.0);
      check_equal(toad_script_get_num(ctx,"exhausted"),1.0);
      check_equal(toad_script_get_num(ctx,"later"),100.0);
    }

    it("delivers sent values and injected exceptions through suspended finally blocks") {
      int rc=toad_script_run(ctx,
          "events=0;function* exchange(){try{let x=yield 'begin';yield x+1;return 42;}"
          "catch(err){events++;yield err.code;return 43;}finally{events+=10;yield 'cleanup';}}"
          "it=exchange();start=it.next().value;next=it.next(20).value;"
          "caught=it.throw({code:21}).value;cleanup=it.next().value;"
          "last=it.next();answer=last.value;done=last.done;"
          "other=exchange();other.next();middle=other.return(44).value;end=other.next().value;");
      if(rc) fprintf(stderr,"Generator exchange failed: %s\n",toad_script_get_error(ctx));
      check_equal(rc,0);
      check_equal(toad_script_get_str(ctx,"start"),"begin");
      check_equal(toad_script_get_num(ctx,"next"),21.0);
      check_equal(toad_script_get_num(ctx,"caught"),21.0);
      check_equal(toad_script_get_str(ctx,"cleanup"),"cleanup");
      check_equal(toad_script_get_num(ctx,"answer"),43.0);
      check_equal(toad_script_get_num(ctx,"done"),1.0);
      check_equal(toad_script_get_str(ctx,"middle"),"cleanup");
      check_equal(toad_script_get_num(ctx,"end"),44.0);
      check_equal(toad_script_get_num(ctx,"events"),21.0);
    }

    it("delegates to arrays and generators and closes for-of on break") {
      int rc=toad_script_run_jit(ctx,
          "closed=0;function* sub(){try{yield* [1,2];yield 3;return 40;}finally{closed++;}}"
          "function* more(){let x=yield* sub();yield x+2;}"
          "sum=0;for(const n of more()){sum+=n;}"
          "it=sub();for(let n of it){if(n==2){break;}}done=it.next().done;"
          "gen=function*(){yield* 'ab';};text='';for(let ch of gen()){text+=ch;}");
      if(rc) fprintf(stderr,"Generator delegation failed: %s\n",toad_script_get_error(ctx));
      check_equal(rc,0);
      check_equal(toad_script_get_num(ctx,"closed"),2.0);
      check_equal(toad_script_get_num(ctx,"sum"),48.0);
      check_equal(toad_script_get_num(ctx,"done"),1.0);
      check_equal(toad_script_get_str(ctx,"text"),"ab");
    }

    it("suspends nested expressions without replaying earlier operands or changing a selected callee") {
      check_equal(toad_script_run(ctx,
          "calls=0;function prior(){calls++;return 40;}"
          "let add=x=>x+40;"
          "function* calc():Generator<number,number,number>{"
          "let n=prior()+(yield 1);return n*((yield 2)+1);}"
          "function* select(){return add(yield 3);}"
          "one=calc();two=calc();three=select();"
          "a=one.next().value;b=two.next().value;c=three.next().value;before=calls;"
          "add=x=>x*2;"), 0);
      check_equal(toad_script_get_num(ctx, "a"), 1.0);
      check_equal(toad_script_get_num(ctx, "b"), 1.0);
      check_equal(toad_script_get_num(ctx, "c"), 3.0);
      check_equal(toad_script_get_num(ctx, "before"), 2.0);
      check_equal(toad_script_run(ctx,
          "x=one.next(2).value;y=two.next(1).value;chosen=three.next(2).value;"
          "u=two.next(1).value;v=one.next(0).value;after=calls;"), 0);
      check_equal(toad_script_get_num(ctx, "x"), 2.0);
      check_equal(toad_script_get_num(ctx, "y"), 2.0);
      check_equal(toad_script_get_num(ctx, "chosen"), 42.0);
      check_equal(toad_script_get_num(ctx, "u"), 82.0);
      check_equal(toad_script_get_num(ctx, "v"), 42.0);
      check_equal(toad_script_get_num(ctx, "after"), 2.0);
    }

    it("respects short circuits, optional receivers and nested delegated completions") {
      check_equal(toad_script_run(ctx,
          "function* inner(){yield 2;return 40;}"
          "function* select(){let obj=null;let n=0;n&&=yield 8;"
          "let a=false&&(yield 9);let b=true||(yield 10);let c=1?" "? (yield 11);"
          "let d=obj?.[yield 12];let f=obj?.call(yield 13);"
          "return (yield 1)?(yield 14):(yield* inner())+(yield 3);}"
          "it=select();a=it.next().value;b=it.next(false).value;c=it.next().value;"
          "answer=it.next(2).value;"
          "function* outer(){return yield 2+(yield 1);}"
          "it=outer();it.next();mid=it.next(40).value;last=it.next(43).value;"), 0);
      check_equal(toad_script_get_num(ctx, "a"), 1.0);
      check_equal(toad_script_get_num(ctx, "b"), 2.0);
      check_equal(toad_script_get_num(ctx, "c"), 3.0);
      check_equal(toad_script_get_num(ctx, "answer"), 42.0);
      check_equal(toad_script_get_num(ctx, "mid"), 42.0);
      check_equal(toad_script_get_num(ctx, "last"), 43.0);
    }

    it("preserves the order of yielded values in calls, spreads, templates and destructuring") {
      check_equal(toad_script_run(ctx,
          "reads=0;class Cell{constructor(public n:number){}"
          "get plus(){reads++;return x=>this.n+x;}}"
          "function* work(){let obj=new Cell(yield 1);let n=obj.plus(yield 2);"
          "let [a,b]=[n,...(yield 3)];let r={x:a,...(yield 4)};"
          "let values=[r.x,r.y];values.push(yield 5);"
          "return `result=${values[yield 6]+values[1]+values[2]+b}`;}"
          "it=work();it.next();second=it.next(30).value;before=reads;"
          "third=it.next(4).value;fourth=it.next([1]).value;"
          "fifth=it.next({y:5}).value;sixth=it.next(2).value;"
          "answer=it.next(0).value;"), 0);
      check_equal(toad_script_get_num(ctx, "second"), 2.0);
      check_equal(toad_script_get_num(ctx, "third"), 3.0);
      check_equal(toad_script_get_num(ctx, "fourth"), 4.0);
      check_equal(toad_script_get_num(ctx, "fifth"), 5.0);
      check_equal(toad_script_get_num(ctx, "sixth"), 6.0);
      check_equal(toad_script_get_num(ctx, "before"), 1.0);
      check_equal(toad_script_get_num(ctx, "reads"), 1.0);
      check_equal(toad_script_get_str(ctx, "answer"), "result=42");
    }

    it("resumes switch labels in order and never visits a label after the first match") {
      check_equal(toad_script_run(ctx,
          "checks=0;closed=0;function key(){checks++;return 40;}"
          "function* choose(){try{switch(yield 1){"
          "case 0:return 42;case key()+(yield 2):yield 3;break;"
          "case key()+(yield 4):return 7;default:return 8;}return 42;"
          "}catch{return 9;}finally{closed++;}}"
          "let it=choose();a=it.next().value;b=it.next(42).value;before=checks;"
          "c=it.next(2).value;answer=it.next().value;after=checks;"
          "it=choose();it.next();early=it.next(0).value;skipped=checks;"
          "it=choose();it.next();it.next(42);later=it.next(1).value;fallback=it.next(1).value;"
          "it=choose();it.next();it.next(42);caught=it.throw('stop').value;"
          "it=choose();it.next();it.next(42);forced=it.return(5).value;"), 0);
      check_equal(toad_script_get_num(ctx, "a"), 1.0);
      check_equal(toad_script_get_num(ctx, "b"), 2.0);
      check_equal(toad_script_get_num(ctx, "c"), 3.0);
      check_equal(toad_script_get_num(ctx, "before"), 1.0);
      check_equal(toad_script_get_num(ctx, "after"), 1.0);
      check_equal(toad_script_get_num(ctx, "answer"), 42.0);
      check_equal(toad_script_get_num(ctx, "early"), 42.0);
      check_equal(toad_script_get_num(ctx, "skipped"), 1.0);
      check_equal(toad_script_get_num(ctx, "later"), 4.0);
      check_equal(toad_script_get_num(ctx, "fallback"), 8.0);
      check_equal(toad_script_get_num(ctx, "caught"), 9.0);
      check_equal(toad_script_get_num(ctx, "forced"), 5.0);
      check_equal(toad_script_get_num(ctx, "closed"), 5.0);
    }

    it("resumes each loop header in its proper phase, including continue and abrupt completion") {
      check_equal(toad_script_run(ctx,
          "closed=0;function* loop(){let n=0;try{"
          "for(let i=(yield 1);(yield i);i+=(yield 2)){n+=i;continue;}"
          "do{n++;}while((yield n)<0);while(yield n){n++;}return n;"
          "}finally{closed++;}}"
          "let it=loop();init=it.next().value;cond=it.next(40).value;post=it.next(true).value;"
          "next=it.next(2).value;once=it.next(false).value;start=it.next(1).value;"
          "last=it.next(true).value;answer=it.next(false).value;"
          "it=loop();it.next();it.return(1);"
          "function* consume(){let n=0;for(let x of (yield 1))n+=x;return n;}"
          "let stream=consume();stream.next();sum=stream.next([40,2]).value;"), 0);
      check_equal(toad_script_get_num(ctx, "init"), 1.0);
      check_equal(toad_script_get_num(ctx, "cond"), 40.0);
      check_equal(toad_script_get_num(ctx, "post"), 2.0);
      check_equal(toad_script_get_num(ctx, "next"), 42.0);
      check_equal(toad_script_get_num(ctx, "once"), 41.0);
      check_equal(toad_script_get_num(ctx, "start"), 41.0);
      check_equal(toad_script_get_num(ctx, "last"), 42.0);
      check_equal(toad_script_get_num(ctx, "answer"), 42.0);
      check_equal(toad_script_get_num(ctx, "closed"), 2.0);
      check_equal(toad_script_get_num(ctx, "sum"), 42.0);
    }

    it("consumes each spread before evaluating a later yield or closing the outer generator") {
      check_equal(toad_script_run(ctx,
          "started=0;closed=0;function* values(){try{started++;yield 38;}finally{closed++;}}"
          "function add(a,b,c){return a+b+c;}let xs=[3];"
          "function* collect(){return add(...values(),...xs,(yield 1));}"
          "let it=collect();first=it.next().value;ran=started;clean=closed;"
          "xs[0]=100;answer=it.next(1).value;it=collect();it.next();it.return(0);"
          "function* gather(){return [...(yield 1),...(yield 2),(yield 3)];}"
          "let sequence=gather();sequence.next();sequence.next(values());"
          "sent=closed;sequence.next([3]);let row=sequence.next(1).value;"
          "sum=row[0]+row[1]+row[2];"), 0);
      check_equal(toad_script_get_num(ctx, "first"), 1.0);
      check_equal(toad_script_get_num(ctx, "ran"), 1.0);
      check_equal(toad_script_get_num(ctx, "clean"), 1.0);
      check_equal(toad_script_get_num(ctx, "answer"), 42.0);
      check_equal(toad_script_get_num(ctx, "sent"), 3.0);
      check_equal(toad_script_get_num(ctx, "started"), 3.0);
      check_equal(toad_script_get_num(ctx, "closed"), 3.0);
      check_equal(toad_script_get_num(ctx, "sum"), 42.0);
    }

    it("propagates partial spread errors before a later yield and still runs finally") {
      check_equal(toad_script_run(ctx,
          "closed=0;function* bad(){try{yield {n:1};throw 'x';}finally{closed++;}}"
          "function* read(source){try{return [...source,(yield 1)];}catch{return 42;}}"
          "partial=read(bad()).next().value;invalid=read(0).next().value;"), 0);
      check_equal(toad_script_get_num(ctx, "closed"), 1.0);
      check_equal(toad_script_get_num(ctx, "partial"), 42.0);
      check_equal(toad_script_get_num(ctx, "invalid"), 42.0);
    }

    it("selects a constructor before suspension and resumes both operands of instanceof") {
      check_equal(toad_script_run(ctx,
          "class A{constructor(public x:number){}}class B{x=0;}let C=A;"
          "function* make(){return new C(yield 1);}let it=make();it.next();C=B;"
          "let instance=it.next(42).value;answer=instance.x;"
          "function* test(){return (yield 1) instanceof (yield 2);}"
          "let match=test();match.next();second=match.next(instance).value;"
          "result=match.next(A).value?1:0;"), 0);
      check_equal(toad_script_get_num(ctx, "answer"), 42.0);
      check_equal(toad_script_get_num(ctx, "second"), 2.0);
      check_equal(toad_script_get_num(ctx, "result"), 1.0);
    }

    it("preserves one getter, key and setter evaluation across a suspended nested write") {
      check_equal(toad_script_run(ctx,
          "reads=0;writes=0;keys=0;function key(){keys++;return 0;}"
          "class Cell{xs=[40];get list(){reads++;return this.xs;}"
          "set list(v){writes++;this.xs=v;}}"
          "function* update(){let cell=new Cell();cell.list[key()]+=yield 1;"
          "let index=[cell.xs[0]];index[yield 2]+=(yield 3);"
          "let box={x:0};box.x=yield 4;box.x?" "?=yield 5;return index[0]+box.x;}"
          "it=update();a=it.next().value;before=reads;pending=writes;"), 0);
      check_equal(toad_script_get_num(ctx, "before"), 1.0);
      check_equal(toad_script_get_num(ctx, "pending"), 0.0);
      check_equal(toad_script_run(ctx,
          "b=it.next(1).value;c=it.next(0).value;d=it.next(0).value;answer=it.next(1).value;"), 0);
      check_equal(toad_script_get_num(ctx, "reads"), 1.0);
      check_equal(toad_script_get_num(ctx, "keys"), 1.0);
      check_equal(toad_script_get_num(ctx, "writes"), 1.0);
      check_equal(toad_script_get_num(ctx, "a"), 1.0);
      check_equal(toad_script_get_num(ctx, "b"), 2.0);
      check_equal(toad_script_get_num(ctx, "c"), 3.0);
      check_equal(toad_script_get_num(ctx, "d"), 4.0);
      check_equal(toad_script_get_num(ctx, "answer"), 42.0);
    }

    it("selects computed keys in path order without replaying an accessor") {
      check_equal(toad_script_run(ctx,
          "reads=0;writes=0;class Box{v=[[40]];"
          "get entries(){reads++;return this.v;}set entries(xs){writes++;this.v=xs;}}"
          "function* g(){let box=new Box();box.entries[yield 1][yield 2]+=yield 3;"
          "return box.v[0][0];}let it=g();a=it.next().value;initial=reads;"
          "b=it.next(0).value;c=it.next(0).value;before=writes;answer=it.next(2).value;"
          "function* nested(){let data={rows:[{value:40}]};"
          "data[yield 1][(yield 2)+0][yield 3]+=yield 4;"
          "return data.rows[yield 5].value?" "?=yield 6;}"
          "let record=nested();record.next();record.next('rows');record.next(0);"
          "record.next('value');last=record.next(2).value;sum=record.next(0).value;"), 0);
      check_equal(toad_script_get_num(ctx, "a"), 1.0);
      check_equal(toad_script_get_num(ctx, "b"), 2.0);
      check_equal(toad_script_get_num(ctx, "c"), 3.0);
      check_equal(toad_script_get_num(ctx, "initial"), 1.0);
      check_equal(toad_script_get_num(ctx, "before"), 0.0);
      check_equal(toad_script_get_num(ctx, "reads"), 1.0);
      check_equal(toad_script_get_num(ctx, "writes"), 1.0);
      check_equal(toad_script_get_num(ctx, "answer"), 42.0);
      check_equal(toad_script_get_num(ctx, "last"), 5.0);
      check_equal(toad_script_get_num(ctx, "sum"), 42.0);
    }

    it("rejects field replacement during ordinary and suspended key evaluation") {
      check_equal(toad_script_run(ctx,
          "class C{rows=[40];}let x=new C();errors=0;closed=0;"
          "function key(){x.rows=[20];return 0;}try{x.rows[key()]+=2;}catch{errors++;}"
          "afterKey=x.rows[0];"
          "function* g(){try{x.rows[yield 1]+=yield 2;}catch{errors++;}finally{closed++;}}"
          "let it=g();it.next();x.rows=[42];it.next(0);"
          "it=g();it.next();it.return(0);it=g();it.next();it.throw('stop');"
          "answer=x.rows[0];"), 0);
      check_equal(toad_script_get_num(ctx, "afterKey"), 20.0);
      check_equal(toad_script_get_num(ctx, "errors"), 3.0);
      check_equal(toad_script_get_num(ctx, "closed"), 3.0);
      check_equal(toad_script_get_num(ctx, "answer"), 42.0);
    }

    it("does not redirect a selected nested write when a replacement reuses the same address") {
      check_equal(toad_script_run(ctx,
          "errors=0;class C{rows=[40];static items=[40];}let cell=new C();"
          "let data={rows:[40],other:[40]};let matrix=[[40],[40]];"
          "function* field(){try{cell.rows[yield 1]+=2;}catch{errors++;}}"
          "function* shared(){try{C.items[yield 1]+=2;}catch{errors++;}}"
          "function* slot(key){try{data[key][yield 1]+=2;}catch{errors++;}}"
          "function* row(key){try{matrix[key][yield 1]+=2;}catch{errors++;}}"
          "let a=field();let b=shared();let c=slot('rows');let d=slot('other');"
          "let firstRow=row(0);let secondRow=row(1);a.next();b.next();c.next();d.next();firstRow.next();secondRow.next();"
          "cell.rows=[10];cell.rows=[20];C.items=[11];C.items=[21];"
          "data.rows=[12];data['rows']=[22];matrix[0]=[13];matrix[0]=[23];"
          "c.next(0);firstRow.next(0);a.next(0);b.next(0);d.next(0);secondRow.next(0);"
          "instance=cell.rows[0];sharedValue=C.items[0];fieldValue=data.rows[0];item=matrix[0][0];"
          "sibling=data.other[0];nextRow=matrix[1][0];"), 0);
      check_equal(toad_script_get_num(ctx, "errors"), 4.0);
      check_equal(toad_script_get_num(ctx, "instance"), 20.0);
      check_equal(toad_script_get_num(ctx, "sharedValue"), 21.0);
      check_equal(toad_script_get_num(ctx, "fieldValue"), 22.0);
      check_equal(toad_script_get_num(ctx, "item"), 23.0);
      check_equal(toad_script_get_num(ctx, "sibling"), 42.0);
      check_equal(toad_script_get_num(ctx, "nextRow"), 42.0);
    }

    it("tracks only the selected slot across script replacement and releases unfinished paths") {
      check_equal(toad_script_run(ctx,
          "let table={xs:[40],ys:[39]};"
          "function* g(k){try{table[k][yield 1]+=yield 2;return table[k][0];}catch{return -1;}}"
          "first=g('xs');second=g('ys');first.next();second.next();"), 0);
      check_equal(toad_script_run(ctx,
          "table.xs=[4];table.xs=[5];discarded=first.next(0).value;"
          "ready=second.next(0).value;answer=second.next(3).value;"
          "pending=g('xs');pending.next();"), 0);
      check_equal(toad_script_get_num(ctx, "discarded"), -1.0);
      check_equal(toad_script_get_num(ctx, "ready"), 2.0);
      check_equal(toad_script_get_num(ctx, "answer"), 42.0);
    }

    it("cancels suspended writes on replacement, throw or return and still unwinds finally") {
      check_equal(toad_script_run(ctx,
          "let data={xs:[40],x:40};closed=0;errors=0;"
          "function* increment(){try{data.xs[0]+=yield 1;}catch{errors++;}finally{closed++;}}"
          "function* assign(){try{data.x=yield 1;}catch{errors++;}finally{closed++;}}"
          "let it=increment();it.next();data.xs=[7];it.next(2);array=data.xs[0];"
          "it=assign();it.next();data={xs:[8],x:9};it.next(2);member=data.x;"
          "it=increment();it.next();it.throw('stop');"
          "it=increment();it.next();answer=it.return(42).value;end=data.xs[0];"), 0);
      check_equal(toad_script_get_num(ctx, "array"), 7.0);
      check_equal(toad_script_get_num(ctx, "member"), 9.0);
      check_equal(toad_script_get_num(ctx, "errors"), 3.0);
      check_equal(toad_script_get_num(ctx, "closed"), 4.0);
      check_equal(toad_script_get_num(ctx, "answer"), 42.0);
      check_equal(toad_script_get_num(ctx, "end"), 8.0);
    }

    it("resumes nested destructuring defaults in order without repeating bindings or reading a new source") {
      check_equal(toad_script_run(ctx,
          "calls=0;input={row:[20],tag:{},x:2};"
          "function* g(){const {first=++calls,row:[a,b=yield a],tag:{n=yield b},...rest}=input;"
          "return a+b+n+rest.x;}"
          "it=g();a=it.next().value;input.x=999;"), 0);
      check_equal(toad_script_run(ctx,
          "b=it.next(10).value;answer=it.next(10).value;"
          "function* h(){let {present=yield 99,missing=yield present+1}={present:20};"
          "return present+missing;}let other=h();selected=other.next().value;"
          "combined=other.next(22).value;"), 0);
      check_equal(toad_script_get_num(ctx, "calls"), 1.0);
      check_equal(toad_script_get_num(ctx, "a"), 20.0);
      check_equal(toad_script_get_num(ctx, "b"), 10.0);
      check_equal(toad_script_get_num(ctx, "answer"), 42.0);
      check_equal(toad_script_get_num(ctx, "selected"), 21.0);
      check_equal(toad_script_get_num(ctx, "combined"), 42.0);
    }

    it("stages existing targets across yield and discards them on abrupt completion") {
      check_equal(toad_script_run_jit(ctx,
          "let x=4;let y=5;closed=0;"
          "function* g(){try{let result=([x,y=yield x]=[40]);return result[0]+y;}"
          "catch(err){return err;}finally{closed++;}}"
          "let i=g();before=i.next().value;thrown=i.throw(7).value;"
          "i=g();i.next();early=i.return(9).value;unchanged=x+y;"
          "i=g();i.next();pending=x;sum=i.next(2).value;finalX=x;finalY=y;"), 0);
      check_equal(toad_script_get_num(ctx, "before"), 4.0);
      check_equal(toad_script_get_num(ctx, "thrown"), 7.0);
      check_equal(toad_script_get_num(ctx, "early"), 9.0);
      check_equal(toad_script_get_num(ctx, "unchanged"), 9.0);
      check_equal(toad_script_get_num(ctx, "pending"), 4.0);
      check_equal(toad_script_get_num(ctx, "sum"), 42.0);
      check_equal(toad_script_get_num(ctx, "finalX"), 40.0);
      check_equal(toad_script_get_num(ctx, "finalY"), 2.0);
      check_equal(toad_script_get_num(ctx, "closed"), 3.0);
    }

    it("handles yielded sources, delegates, typed defaults and per-iteration patterns") {
      check_equal(toad_script_run(ctx,
          "function* inner(){yield 2;return 20;}"
          "function* outer(){let [a=yield* inner(),b=(yield a)+2]=yield 1;return a+b;}"
          "let i=outer();first=i.next().value;second=i.next([]).value;"
          "third=i.next().value;total=i.next(20).value;"
          "function* typed():Generator<number,number,number>{"
          "let {x=yield 2}:{x?:number}={};return x;}"
          "let item=typed();item.next();typedResult=item.next(42).value;"
          "function* pairs(){for(const [x=yield 1,y=yield x] of [[],[30]]){yield x+y;}}"
          "let it=pairs();it.next();it.next(40);one=it.next(2).value;"
          "next=it.next().value;two=it.next(12).value;"), 0);
      check_equal(toad_script_get_num(ctx, "first"), 1.0);
      check_equal(toad_script_get_num(ctx, "second"), 2.0);
      check_equal(toad_script_get_num(ctx, "third"), 20.0);
      check_equal(toad_script_get_num(ctx, "total"), 42.0);
      check_equal(toad_script_get_num(ctx, "typedResult"), 42.0);
      check_equal(toad_script_get_num(ctx, "one"), 42.0);
      check_equal(toad_script_get_num(ctx, "next"), 30.0);
      check_equal(toad_script_get_num(ctx, "two"), 42.0);
    }

    it("reclaims abandoned source snapshots and staged captures without invalidating a live pattern") {
      check_equal(toad_script_run(ctx,
          "function* capture(n){let f=null;let x=0;"
          "[f,x=yield 1]=[()=>n];return f()+x;}kept=capture(40);kept.next();"), 0);
      check_equal(toad_script_compile_ast(ctx, "temp=capture(10);temp.next();temp=null;"), 0);
      toad_script_memory_stats_t warm, end;
      check_equal(toad_script_exec_ast(ctx), 0);
      check_equal(toad_script_get_memory_stats(ctx, &warm), 0);
      for (int i=0;i<512;++i) check_equal(toad_script_exec_ast(ctx), 0);
      check_equal(toad_script_get_memory_stats(ctx, &end), 0);
      check_equal(end.context_bytes, warm.context_bytes);
      check_equal(toad_script_run(ctx, "answer=kept.next(2).value;"), 0);
      check_equal(toad_script_get_num(ctx, "answer"), 42.0);
    }

    it("rejects invalid yield positions and prevents reentrant generator execution") {
      check_equal(toad_script_compile_ast(ctx,"yield 1;"),-1);
      check_contains(toad_script_get_error(ctx),"outside a generator");
      check_equal(toad_script_compile_ast(ctx,"function* f(x=yield 2){return x;}"),-1);
      check_contains(toad_script_get_error(ctx),"yield");
      check_equal(toad_script_compile_ast(ctx,"function* f(){function g(){yield 1;}}"),-1);
      check_equal(toad_script_compile_ast(ctx,"for await(let x in [1]){}"),-1);
      check_equal(toad_script_run(ctx,
          "function* f(){yield it.next();}it=f();err=0;"
          "try{it.next();}catch(ex){err=1;}done=it.next().done;"),0);
      check_equal(toad_script_get_num(ctx,"err"),1.0);
      check_equal(toad_script_get_num(ctx,"done"),1.0);
    }

    it("checks yield, return and sent values for typed generators even after recompilation") {
      int rc=toad_script_run(ctx,
          "function* send(n:number):Generator<number,string,number>{"
          "let x:number=yield n;yield x+n;return 'end';}"
          "let stream:Generator<number,string,number>=send(20);"
          "first=stream.next().value;");
      if(rc) fprintf(stderr,"Typed generator failed: %s\n",toad_script_get_error(ctx));
      check_equal(rc,0);
      check_equal(toad_script_get_num(ctx,"first"),20.0);
      check_equal(toad_script_run(ctx,"stream.next('wrong');"),-1);
      check_contains(toad_script_get_error(ctx),"Generator input");
      check_equal(toad_script_run(ctx,"v=stream.next(22).value;t=stream.next().value;"),0);
      check_equal(toad_script_get_num(ctx,"v"),42.0);
      check_equal(toad_script_get_str(ctx,"t"),"end");
      const char *invalid[] = {
          "function* f():number{yield 1;}",
          "function* f():Generator<number>{yield 'x';}",
          "function* f():Generator<number,string>{yield 1;return 3;}",
          "function* f():Generator<number,string>{yield 1;}",
          "function* f():Generator<number>{yield* [1,'x'];}",
          "function* f():Generator<number>{yield* false;}",
          "function* f():Generator<number>{yield 1;} for(let x of f()){let y:string=x;}",
          "function* f():Generator<number,number,string>{yield 1;return 2;}f().next(2);"
      };
      for(size_t i=0;i<sizeof(invalid)/sizeof(invalid[0]);++i){
        int status=toad_script_compile_ast(ctx,invalid[i]);
        if(status!=-1) fprintf(stderr,"Unexpected success for %s\n",invalid[i]);
        check_equal(status,-1);
        check_contains(toad_script_get_error(ctx),"Type error");
      }
    }

    it("spreads finite iterators into calls and arrays and applies the caller loop budget") {
      check_equal(toad_script_run(ctx,
          "function* seq(){yield 20;yield 22;}"
          "function sum(a,b){return a+b;}xs=[1,...seq(),3];"
          "r=sum(...seq());s=xs[1]+xs[2];length=xs.length;"),0);
      check_equal(toad_script_get_num(ctx,"r"),42.0);
      check_equal(toad_script_get_num(ctx,"s"),42.0);
      check_equal(toad_script_get_num(ctx,"length"),4.0);
      ctx->env.max_loop_iterations=5;
      check_equal(toad_script_run(ctx,
          "function* endless(){while(true){yield 1;}}xs=[...endless()];"),-1);
      check_equal(toad_script_run(ctx,"a=42;"),0);
      check_equal(toad_script_get_num(ctx,"a"),42.0);
    }

    it("retains generator closures and structured arguments through function return") {
      int rc=toad_script_run(ctx,
          "function make(seed){function* values(input){"
          "for(let x of input){if(x===2){continue;}yield ()=>seed+x;}"
          "while(seed<40){seed++;yield ()=>seed;}do{yield ()=>42;}while(false);}"
          "return values([1,2,3]);}"
          "it=make(39);a=it.next().value;b=it.next().value;"
          "c=it.next().value;d=it.next().value;done=it.next().done;"
          "s=a()+b()+c()+d();");
      if(rc) fprintf(stderr,"Generator closure failed: %s\n",toad_script_get_error(ctx));
      check_equal(rc,0);
      check_equal(toad_script_get_num(ctx,"s"),166.0);
      check_equal(toad_script_get_num(ctx,"done"),1.0);
    }

    it("forwards next, throw and return to delegated generators without replay") {
      check_equal(toad_script_run(ctx,
          "trace=0;function* sub(){try{let n=yield 1;yield n;return 7;}"
          "catch(err){return err.code;}finally{trace++;}}"
          "function* parent(){try{return yield* sub();}finally{trace+=10;}}"
          "it=parent();it.next();v=it.next(42).value;r=it.throw({code:42}).value;"
          "other=parent();other.next();q=other.return(42).value;"
          "unstarted=parent();u=unstarted.return(42).value;"),0);
      check_equal(toad_script_get_num(ctx,"trace"),22.0);
      check_equal(toad_script_get_num(ctx,"v"),42.0);
      check_equal(toad_script_get_num(ctx,"r"),42.0);
      check_equal(toad_script_get_num(ctx,"q"),42.0);
      check_equal(toad_script_get_num(ctx,"u"),42.0);
    }

    it("uses bounded slice indices for strings, vectors, lists and optional chains") {
      int rc=toad_script_run(ctx,
          "text='Hello world';a=text[0..5];b=text[-5..];c=text[..5].toUpperCase();"
          "lower=c.toLowerCase();swapped=text.substring(5,0);end=text.substr(-5,5);"
          "xs=[10,20,30,40];front=xs[..2].join(',');back=xs[-2..].join(',');"
          "copy=xs[..];copy[1]=99;original=xs[1];"
          "mixed=[1,'two',3];mid=mixed[1..2][0];"
          "wide=xs[-1e100..1e100].length;empty=xs[3..1].length;"
          "missing=null;ticks=0;opt=missing?.[ticks++..ticks++]??42;");
      if(rc) fprintf(stderr,"Slice failed: %s\n",toad_script_get_error(ctx));
      check_equal(rc,0);
      check_equal(toad_script_get_str(ctx,"a"),"Hello");
      check_equal(toad_script_get_str(ctx,"b"),"world");
      check_equal(toad_script_get_str(ctx,"c"),"HELLO");
      check_equal(toad_script_get_str(ctx,"lower"),"hello");
      check_equal(toad_script_get_str(ctx,"swapped"),"Hello");
      check_equal(toad_script_get_str(ctx,"end"),"world");
      check_equal(toad_script_get_str(ctx,"front"),"10,20");
      check_equal(toad_script_get_str(ctx,"back"),"30,40");
      check_equal(toad_script_get_num(ctx,"original"),20.0);
      check_equal(toad_script_get_str(ctx,"mid"),"two");
      check_equal(toad_script_get_num(ctx,"wide"),4.0);
      check_equal(toad_script_get_num(ctx,"empty"),0.0);
      check_equal(toad_script_get_num(ctx,"ticks"),0.0);
      check_equal(toad_script_get_num(ctx,"opt"),42.0);
    }

    it("retains slice receivers and stops at the first failed bound") {
      check_equal(toad_script_run(ctx,
          "xs=['a','b','c'];function reset(){xs=[0];return 1;}"
          "old=xs[reset()..3].join('');fresh=xs.length;"
          "hits=0;function fail(){throw 'bad';}"
          "try{old=xs[fail()..hits++];}catch(err){hits+=10;}"),0);
      check_equal(toad_script_get_str(ctx,"old"),"bc");
      check_equal(toad_script_get_num(ctx,"fresh"),1.0);
      check_equal(toad_script_get_num(ctx,"hits"),10.0);
      check_equal(toad_script_run(ctx,"[1,2]['wrong'..1];"),-1);
      check_equal(toad_script_run(ctx,"'abc'.slice('x');"),-1);
    }

    it("distinguishes absent optional callees from present non-functions") {
      check_equal(toad_script_run(ctx,
          "obj={n:0,fn:x=>x+1};counter=0;"
          "a=obj.missing?.(counter++)??20;b=obj['missing']?.(counter++)??22;"
          "success=obj.fn?.(41);failed=0;try{obj.n?.();}catch(err){failed=1;}"),0);
      check_equal(toad_script_get_num(ctx,"a"),20.0);
      check_equal(toad_script_get_num(ctx,"b"),22.0);
      check_equal(toad_script_get_num(ctx,"counter"),0.0);
      check_equal(toad_script_get_num(ctx,"success"),42.0);
      check_equal(toad_script_get_num(ctx,"failed"),1.0);
    }

    it("decodes hexadecimal and Unicode escapes in strings, object keys and copied functions") {
      int rc=toad_script_run(ctx,
          "function hello(){return '\\u4E2D\\u6587\\uD83D\\uDE03';}"
          "same=hello()===\"\\u{4E2D}\\u{6587}\\u{1F603}\";"
          "x={'\\x61':42};value=x.a;letter='\\xE9';"
          "nul='a\\u0000b';length=nul.length;hex='\\x41\\x42';");
      if(rc) fprintf(stderr,"Escapes failed: %s\n",toad_script_get_error(ctx));
      check_equal(rc,0);
      check_equal(toad_script_get_num(ctx,"same"),1.0);
      check_equal(toad_script_get_num(ctx,"value"),42.0);
      check_equal(toad_script_get_num(ctx,"length"),3.0);
      check_equal(toad_script_get_str(ctx,"hex"),"AB");
      check_equal(toad_script_get_str(ctx,"letter"),"\xc3\xa9");
      check_equal(toad_script_run_jit(ctx,"s=hello();"),0);
      check_equal(toad_script_get_str(ctx,"s"),"\xe4\xb8\xad\xe6\x96\x87\xf0\x9f\x98\x83");
    }

    it("rejects malformed escapes, lone surrogates and embedded NUL keys during parsing") {
      const char *bad[]={
          "'\\x4'", "'\\xZZ'", "'\\u0x01'", "'\\u123'", "'\\u{}'", "'\\u{110000}'",
          "'\\u{D800}'", "'\\uDC00'", "'\\uD800'", "'\\uD800\\uD800'", "'\\uD800\\u0000'"
      };
      for(size_t i=0;i<sizeof(bad)/sizeof(bad[0]);++i){
        check_equal(toad_script_compile_ast(ctx,bad[i]),-1);
        check_contains(toad_script_get_error(ctx),"Invalid character escape");
      }
      check_equal(toad_script_compile_ast(ctx,"a=0;\nx='q\\u0';"),-1);
      check_contains(toad_script_get_error(ctx),"line 2, col 5");
      check_equal(toad_script_compile_ast(ctx,"obj={'a\\x00b':1};"),-1);
      check_contains(toad_script_get_error(ctx),"NUL in property name");
    }

    it("hoists nested functions and keeps mutually recursive definitions after frame exit") {
      check_equal(toad_script_run(ctx,
          "function first(){return inner();function inner(){return 42;}}"
          "function make(base){"
          "function even(n){if(n===0){return base;}return odd(n-1);}"
          "function odd(n){if(n===0){return base+1;}return even(n-1);}"
          "return even;}a=first();pred=make(41);"),0);
      check_equal(toad_script_get_num(ctx,"a"),42.0);
      check_equal(toad_script_run_jit(ctx,
          "function odd(n){return 0;}b=pred(9);c=pred(8);"),0);
      check_equal(toad_script_get_num(ctx,"b"),42.0);
      check_equal(toad_script_get_num(ctx,"c"),41.0);
    }

    it("captures hoisted var declarations and sibling functions in a returned arrow") {
      check_equal(toad_script_run(ctx,
          "function outer(seed){"
          "function read(x){return n+x;}function apply(x){return ()=>read(x);}"
          "var n=seed;return apply(2);}"
          "a=outer(40);b=outer(39);r=a();s=b();"),0);
      check_equal(toad_script_get_num(ctx,"r"),42.0);
      check_equal(toad_script_get_num(ctx,"s"),41.0);
    }

    it("hoists var across conditional blocks and leaves lexical names uninitialized") {
      check_equal(toad_script_run(ctx,
          "value=99;function outer(){before=value;"
          "if(true){var value=42;}return [before,value];}"
          "pair=outer();early=pair[0]===null;late=pair[1];"
          "function check(){function read(){return x;}return read();let x=1;}"
          "caught=0;try{check();}catch(err){caught=1;}"),0);
      check_equal(toad_script_get_num(ctx,"early"),1.0);
      check_equal(toad_script_get_num(ctx,"late"),42.0);
      check_equal(toad_script_get_num(ctx,"value"),99.0);
      check_equal(toad_script_get_num(ctx,"caught"),1.0);
    }

    it("writes destructured values to their defining scope and preserves contracts") {
      check_equal(toad_script_run(ctx,
          "let n:number=0;let text:string='before';"
          "{let local=1;[n,text]=[41,'after'];}"
          "function update(){map{a:n}={a:42};}update();"),0);
      check_equal(toad_script_get_num(ctx,"n"),42.0);
      check_equal(toad_script_get_str(ctx,"text"),"after");
      check_equal(toad_script_run(ctx,
          "caught=0;try{[text,n]=['wrong','bad'];}catch(err){caught=1;}"),0);
      check_equal(toad_script_get_num(ctx,"caught"),1.0);
      check_equal(toad_script_get_num(ctx,"n"),42.0);
      check_equal(toad_script_get_str(ctx,"text"),"after");
      check_equal(toad_script_compile_ast(ctx,"let count:number=1;[count]=['bad'];"),-1);
      check_contains(toad_script_get_error(ctx),"Type error");
    }

    it("keeps destructuring sources stable when a target replaces its own container") {
      check_equal(toad_script_run(ctx,
          "src=['first','second','third'];[src,y,...remaining]=src;"
          "obj={v:'yes',other:'still here'};map{v:obj,...tail}=obj;"
          "last=remaining[0];other=tail.other;"),0);
      check_equal(toad_script_get_str(ctx,"src"),"first");
      check_equal(toad_script_get_str(ctx,"y"),"second");
      check_equal(toad_script_get_str(ctx,"last"),"third");
      check_equal(toad_script_get_str(ctx,"obj"),"yes");
      check_equal(toad_script_get_str(ctx,"other"),"still here");
    }

    it("separates lexical captures when a prepared program runs again") {
      toad_script_bind_num(ctx,"seed",40);
      check_equal(toad_script_compile_ast(ctx,
          "let n:number=seed;let get=()=>n;if(seed===40){saved=get;}seed++;"),0);
      check_equal(toad_script_exec_ast(ctx),0);
      check_equal(toad_script_exec_ast(ctx),0);
      check_equal(toad_script_run(ctx,
          "first=saved();second=get();n=42;third=get();fourth=saved();"),0);
      check_equal(toad_script_get_num(ctx,"first"),40.0);
      check_equal(toad_script_get_num(ctx,"second"),41.0);
      check_equal(toad_script_get_num(ctx,"third"),42.0);
      check_equal(toad_script_get_num(ctx,"fourth"),40.0);
    }

    it("reserves var only in its own function including empty loops and destructuring") {
      check_equal(toad_script_run(ctx,
          "key=100;text='outside';function run(n){var n;"
          "if(false){var [text]=['dead'];}for(var key of []){}"
          "function missing(){var n=0;return n;}var count=42;var count;"
          "return key===null&&text===null&&n===42&&count===42&&missing()===0;}"
          "ok=run(42);function* sequence(){yield read();var n=41;yield read();"
          "function read(){return n===null?0:n+1;}}s=sequence();"
          "a=s.next().value;b=s.next().value;"),0);
      check_equal(toad_script_get_num(ctx,"ok"),1.0);
      check_equal(toad_script_get_num(ctx,"key"),100.0);
      check_equal(toad_script_get_str(ctx,"text"),"outside");
      check_equal(toad_script_get_num(ctx,"a"),0.0);
      check_equal(toad_script_get_num(ctx,"b"),42.0);
    }

    it("collects unreachable recursive captures while keeping published callbacks alive") {
      check_equal(toad_script_run(ctx,
          "function make(seed){let f=n=>n===0?seed:g(n-1);"
          "let g=n=>n===0?seed+1:f(n-1);return f;}"
          "function self(seed){let f=n=>n?f(n-1):seed;return f;}"
          "retained=[make(41),self(42)];"),0);
      check_equal(toad_script_compile_ast(ctx,"a=make(5);b=self(6);a=null;b=null;"),0);
      toad_script_memory_stats_t first, last;
      check_equal(toad_script_exec_ast(ctx),0);
      check_equal(toad_script_get_memory_stats(ctx,&first),0);
      for (int i=0;i<512;++i) check_equal(toad_script_exec_ast(ctx),0);
      check_equal(toad_script_get_memory_stats(ctx,&last),0);
      check_equal(last.context_bytes,first.context_bytes);
      check_equal(toad_script_run(ctx,"x=retained[0](3);y=retained[1](4);"),0);
      check_equal(toad_script_get_num(ctx,"x"),42.0);
      check_equal(toad_script_get_num(ctx,"y"),42.0);
    }

    it("drops unconsumed generators stored in local bindings at frame exit") {
      check_equal(toad_script_run(ctx,
          "function start(seed){function* one(){yield seed;}"
          "let first=one();let others=[one(),one()];return 42;}"),0);
      check_equal(toad_script_compile_ast(ctx,"result=start(7);"),0);
      toad_script_memory_stats_t first, last;
      check_equal(toad_script_exec_ast(ctx),0);
      check_equal(toad_script_get_memory_stats(ctx,&first),0);
      for (int i=0;i<128;++i) check_equal(toad_script_exec_ast(ctx),0);
      check_equal(toad_script_get_memory_stats(ctx,&last),0);
      check_equal(last.context_bytes,first.context_bytes);
      check_equal(toad_script_get_num(ctx,"result"),42.0);
    }

    it("collects callbacks reachable only through a captured collection") {
      check_equal(toad_script_run(ctx,
          "function make(seed){let slots=[];let f=n=>n===0?seed:slots[0](n-1);"
          "slots.push(f);return f;}saved=make(42);"),0);
      check_equal(toad_script_compile_ast(ctx,"tmp=make(2);tmp=null;"),0);
      toad_script_memory_stats_t first, last;
      check_equal(toad_script_exec_ast(ctx),0);
      check_equal(toad_script_get_memory_stats(ctx,&first),0);
      for(int i=0;i<128;++i) check_equal(toad_script_exec_ast(ctx),0);
      check_equal(toad_script_get_memory_stats(ctx,&last),0);
      check_equal(last.context_bytes,first.context_bytes);
      check_equal(toad_script_run(ctx,"result=saved(2);"),0);
      check_equal(toad_script_get_num(ctx,"result"),42.0);
    }

    it("keeps old classes and bound methods callable without retaining every generation") {
      toad_script_bind_num(ctx,"generation",0);
      check_equal(toad_script_compile_ast(ctx,
          "class Base{read(){return this.value;}}"
          "class Box extends Base{value:number;constructor(n:number){this.value=n;}"
          "answer(){return super.read()+2;}}"
          "box=new Box(40+generation);if(generation===0){keep=box;old=box.answer;Old=Box;}"
          "generation++;"),0);
      toad_script_memory_stats_t first, last;
      /* Populate both generations of handles and the pool's recycle list. */
      for (int i=0;i<4;++i) check_equal(toad_script_exec_ast(ctx),0);
      check_equal(toad_script_get_memory_stats(ctx,&first),0);
      for(int i=0;i<128;++i) check_equal(toad_script_exec_ast(ctx),0);
      check_equal(toad_script_get_memory_stats(ctx,&last),0);
      check_equal(last.context_bytes,first.context_bytes);
      int status=toad_script_run(ctx,
          "a=old();b=keep.answer();c=box.answer();d=keep instanceof Old;different=keep instanceof Box;");
      if (status!=0) fprintf(stderr,"Class lifetime check failed: %s\n",toad_script_get_error(ctx));
      check_equal(status,0);
      check_equal(toad_script_get_num(ctx,"a"),42.0);
      check_equal(toad_script_get_num(ctx,"b"),42.0);
      check_equal(toad_script_get_num(ctx,"c"),173.0);
      check_equal(toad_script_get_num(ctx,"d"),1.0);
      check_equal(toad_script_get_num(ctx,"different"),0.0);
    }

    it("releases replaced instances and their owned fields across repeated executions") {
      check_equal(toad_script_run(ctx,
          "class Record{value:string;constructor(v:string){this.value=v;}get(){return this.value;}}"
          "saved=new Record('kept');"),0);
      check_equal(toad_script_compile_ast(ctx,
          "item=new Record('again');listOfItems=[item];text=item.get();"),0);
      toad_script_memory_stats_t first, last;
      /* Populate both generations of handles and the pool's recycle list. */
      for (int i=0;i<4;++i) check_equal(toad_script_exec_ast(ctx),0);
      check_equal(toad_script_get_memory_stats(ctx,&first),0);
      for(int i=0;i<512;++i) check_equal(toad_script_exec_ast(ctx),0);
      check_equal(toad_script_get_memory_stats(ctx,&last),0);
      check_equal(last.context_bytes,first.context_bytes);
      check_equal(toad_script_run(ctx,"again=listOfItems[0].get();before=saved.get();"),0);
      check_equal(toad_script_get_str(ctx,"before"),"kept");
      check_equal(toad_script_get_str(ctx,"again"),"again");
    }

    it("collects object cycles while preserving callbacks, aliases and method receivers") {
      check_equal(toad_script_run(ctx,
          "class Node{value:number;constructor(n:number){this.value=n;}"
          "read(){return this.value;}reader(){return ()=>this.value;}}"
          "function pair(n){let x=new Node(n);let y=new Node(n+1);"
          "x.other=y;y.other=x;x.cb=y.reader();return x;}"
          "published=pair(40);alias=published.other;callback=published.cb;"),0);
      check_equal(toad_script_compile_ast(ctx,
          "temporary=pair(3);temporary=null;"),0);
      toad_script_memory_stats_t first, last;
      for(int i=0;i<4;++i) check_equal(toad_script_exec_ast(ctx),0);
      check_equal(toad_script_get_memory_stats(ctx,&first),0);
      for(int i=0;i<128;++i) check_equal(toad_script_exec_ast(ctx),0);
      check_equal(toad_script_get_memory_stats(ctx,&last),0);
      check_equal(last.context_bytes,first.context_bytes);
      check_equal(toad_script_run(ctx,
          "alias.value=42;a=callback();b=published.other.read();same=alias.other===published;"),0);
      check_equal(toad_script_get_num(ctx,"a"),42.0);
      check_equal(toad_script_get_num(ctx,"b"),42.0);
      check_equal(toad_script_get_num(ctx,"same"),1.0);
    }

    it("releases temporary receivers and static method references after rebinding") {
      check_equal(toad_script_compile_ast(ctx,
          "class Box{value:number=42;read(){return this.value;}static answer(){return 42;}}"
          "function build(){return new Box();}function ctor(){return Box;}"
          "read=build().read;staticRead=Box.answer;value=build().value;"
          "matches=build() instanceof ctor();bound=build().read();result=ctor()().value;"),0);
      toad_script_memory_stats_t first, last;
      for(int i=0;i<4;++i) check_equal(toad_script_exec_ast(ctx),0);
      check_equal(toad_script_get_memory_stats(ctx,&first),0);
      for(int i=0;i<128;++i) check_equal(toad_script_exec_ast(ctx),0);
      check_equal(toad_script_get_memory_stats(ctx,&last),0);
      check_equal(last.context_bytes,first.context_bytes);
      check_equal(toad_script_get_num(ctx,"matches"),1.0);
      check_equal(toad_script_get_num(ctx,"value"),42.0);
      check_equal(toad_script_get_num(ctx,"bound"),42.0);
      check_equal(toad_script_get_num(ctx,"result"),42.0);
      check_equal(toad_script_run(ctx,"a=read();b=staticRead();"),0);
      check_equal(toad_script_get_num(ctx,"a"),42.0);
      check_equal(toad_script_get_num(ctx,"b"),42.0);
    }

    it("hoists switch declarations and captures references from the final case") {
      check_equal(toad_script_run(ctx,
          "later=99;function make(seed){start=later;switch(2){case 1:break;"
          "case 2:var later=42;break;}"
          "return n=>{switch(n){case 1:return 0;case 2:return seed+later;}};}"
          "f=make(1);result=f(2);"),0);
      check_equal(toad_script_get_num(ctx,"result"),43.0);
      check_equal(toad_script_get_num(ctx,"later"),99.0);
    }

    it("infers generic arguments and results inside arrays, records and tuples") {
      check_equal(toad_script_run(ctx,
          "type Box<T>={value:T};"
          "function get<T>(box:Box<T>):T{return box.value;}"
          "function first<T>(arr:T[]):T{return arr[0];}"
          "function pair<A,B>(a:A,b:B):[A,B]{return [a,b];}"
          "function wrap<T>(v:T):Box<T>{return {value:v};}"
          "let p:[number,string]=pair(first([40,41]),get({value:'OK'}));"
          "let answer:number=get(wrap(p[0]+2));let text:string=p[1];"),0);
      check_equal(toad_script_get_num(ctx,"answer"),42.0);
      check_equal(toad_script_get_str(ctx,"text"),"OK");
      check_equal(toad_script_compile_ast(ctx,
          "function first<T>(xs:T[]):T{return xs[0];}let a:string=first([1,2]);"),-1);
      check_contains(toad_script_get_error(ctx),"a expects");
      check_equal(toad_script_compile_ast(ctx,
          "function wrap<T>(v:T):{value:T}{return {value:v};}let a:string=wrap(42).value;"),-1);
      check_contains(toad_script_get_error(ctx),"a expects");
      check_equal(toad_script_compile_ast(ctx,
          "function f<T extends number>(a:T[]):T{return a[0];}let x=f(['bad']);"),-1);
      check_contains(toad_script_get_error(ctx),"Generic constraint");
    }

    it("checks tuple and iterable spreads in calls, literals and pushes") {
      check_equal(toad_script_run(ctx,
          "function values():number[]{return [2,3];}"
          "let part:[string,number]=['ok',41];"
          "let tuple:[boolean,string,number]=[true,...part];"
          "let nums:number[]=[1,...values(),4];nums.push(...[5,6],...values());"
          "function add(x:number,y:number):number{return x+y;}"
          "let answer:number=add(...[tuple[2],1]);count=nums.length;"),0);
      check_equal(toad_script_get_num(ctx,"answer"),42.0);
      check_equal(toad_script_get_num(ctx,"count"),8.0);
      const char *invalid[] = {
        "function f(x:number,y:number):number{return x+y;}f(...[1,'oops']);",
        "function f(x:number,y:number):number{return x+y;}f(...[1]);",
        "function f(x:number):number{return x;}f(...[1,2]);",
        "let xs:number[]=[...['bad']];",
        "let xs:number[]=[];xs.push(...[42,'bad']);",
        "function f(...xs:number[]){return xs;}let a:string[]=['x'];f(...a);"
      };
      for(size_t i=0;i<sizeof(invalid)/sizeof(invalid[0]);++i) {
        check_equal(toad_script_compile_ast(ctx,invalid[i]),-1);
        check_contains(toad_script_get_error(ctx),"Type error");
      }
    }

    it("checks explicit generic calls against dynamic inputs before invoking the body") {
      check_equal(toad_script_run(ctx,
          "calls=0;function id<T>(x:T):T{calls++;return x;}"
          "var dynamic='bad';caught=0;try{id<number>(dynamic);}catch(err){caught=1;}"
          "ok=id<string>(dynamic);"),0);
      check_equal(toad_script_get_num(ctx,"calls"),1.0);
      check_equal(toad_script_get_num(ctx,"caught"),1.0);
      check_equal(toad_script_get_str(ctx,"ok"),"bad");
    }

    it("evaluates defaults only for absent members and keeps explicit null") {
      check_equal(toad_script_run(ctx,
          "hits=0;function get(){hits++;return 40;}"
          "let {x=get(),y:z=x+2,kept=1,...rest}={kept:null,name:'ok'};"
          "let [first,,third,missing=third+1]=[1,2,41,];"
          "let [unchanged=get(),empty=get()]=[null];"
          "ok=kept===null&&unchanged===null&&rest.name==='ok';"),0);
      check_equal(toad_script_get_num(ctx,"hits"),2.0);
      check_equal(toad_script_get_num(ctx,"z"),42.0);
      check_equal(toad_script_get_num(ctx,"missing"),42.0);
      check_equal(toad_script_get_num(ctx,"empty"),40.0);
      check_equal(toad_script_get_num(ctx,"ok"),1.0);
    }

    it("keeps destructured parameter defaults alive after the defining function exits") {
      check_equal(toad_script_run(ctx,
          "function outer(seed){return ({x=seed,y=2}={})=>x+y;}"
          "f=outer(40);function pair([x=40,,y=2]=[]){return x+y;}"),0);
      check_equal(toad_script_run_jit(ctx,
          "a=f();b=f({y:3});c=pair();d=pair([1,2,41]);"),0);
      check_equal(toad_script_get_num(ctx,"a"),42.0);
      check_equal(toad_script_get_num(ctx,"b"),43.0);
      check_equal(toad_script_get_num(ctx,"c"),42.0);
      check_equal(toad_script_get_num(ctx,"d"),42.0);
    }

    it("validates destructuring defaults before writes without repeating side effects") {
      check_equal(toad_script_run(ctx,
          "hits=0;function get(){hits++;return 42;}"
          "let n:number=1;let s:string='good';[n=get()]=[];"
          "old=n;n=2;"),0);
      check_equal(toad_script_run(ctx,
          "caught=0;try{[n=get(),s=7]=[];}catch(err){caught=1;}"),0);
      check_equal(toad_script_get_num(ctx,"old"),42.0);
      check_equal(toad_script_get_num(ctx,"hits"),2.0);
      check_equal(toad_script_get_num(ctx,"caught"),1.0);
      check_equal(toad_script_get_num(ctx,"n"),2.0);
      check_equal(toad_script_get_str(ctx,"s"),"good");
      check_equal(toad_script_compile_ast(ctx,"let {n=1,n=2}={};"),-1);
      check_equal(toad_script_compile_ast(ctx,"function f([a,...b,c]){}"),-1);
      check_equal(toad_script_compile_ast(ctx,"let obj={x=1};"),-1);
      check_equal(toad_script_compile_ast(ctx,"function f({n='x'}:{n?:number}){}"),-1);
    }

    it("iterates destructured rows with fresh captures and nested object defaults") {
      check_equal(toad_script_run(ctx,
          "let rows=[{a:40,b:2},{a:41}];fs=[];"
          "for(const {a,b=1} of rows){fs.push(()=>a+b);}"
          "left=fs[0]();right=fs[1]();"
          "function* totals(){for(let [a,b] of [[1,2],[3,4]]){yield a+b;}}"
          "let [x,y]=[...totals()];sum=x+y;"
          "for(var [name,num] of [['ok',42]]){}"
          "let {meta:{key=42}}={meta:{}};"),0);
      check_equal(toad_script_get_num(ctx,"left"),42.0);
      check_equal(toad_script_get_num(ctx,"right"),42.0);
      check_equal(toad_script_get_num(ctx,"sum"),10.0);
      check_equal(toad_script_get_num(ctx,"key"),42.0);
      check_equal(toad_script_get_str(ctx,"name"),"ok");
      check_equal(toad_script_get_num(ctx,"num"),42.0);
    }

    it("accepts shorthand fields, empty objects and spread overrides in expression positions") {
      check_equal(toad_script_run(ctx,
          "let base={id:1};let id=42;let other={id};let combined={...base,...other,label:'ok',};"
          "let empty={};function copy(x){return {...x,answer:id};}"
          "out=copy(combined);value=out.id;answer=out.answer;name=out.label;"),0);
      check_equal(toad_script_get_num(ctx,"value"),42.0);
      check_equal(toad_script_get_num(ctx,"answer"),42.0);
      check_equal(toad_script_get_str(ctx,"name"),"ok");
    }

    it("updates nested map, list and vector locations and evaluates every index once") {
      check_equal(toad_script_run(ctx,
          "rows=[{prices:[40,1]},{prices:[10,20]}];copy=rows;i=0;j=0;"
          "old=rows[i++].prices[j++]++;rows[0].prices[0]+=1;"
          "item=rows[0].prices[0];before=copy[0].prices[0];"
          "matrix=[[1,2],[3,4]];matrix[1][0]=42;cell=matrix[1][0];"
          "o={nested:{name:'a'}};o.nested.name+='b';s=o.nested.name;"
          "rows[1].prices[1]='many';mixed=rows[1].prices[1];"),0);
      check_equal(toad_script_get_num(ctx,"old"),40.0);
      check_equal(toad_script_get_num(ctx,"i"),1.0);
      check_equal(toad_script_get_num(ctx,"j"),1.0);
      check_equal(toad_script_get_num(ctx,"item"),42.0);
      check_equal(toad_script_get_num(ctx,"before"),40.0);
      check_equal(toad_script_get_num(ctx,"cell"),42.0);
      check_equal(toad_script_get_str(ctx,"s"),"ab");
      check_equal(toad_script_get_str(ctx,"mixed"),"many");
    }

    it("rejects invalid nested writes and changes to a selected receiver") {
      check_equal(toad_script_run(ctx,
          "let data:{values:number[]}={values:[41]};"
          "const locked={a:[0]};hits=0;errors=0;"),0);
      check_equal(toad_script_run(ctx,
          "try{data.values[0]='bad';}catch{errors++;}"
          "try{data.values[2]=(hits+=1);}catch{errors++;}"
          "try{locked.a[0]=(hits+=1);}catch{errors++;}"
          "function replace(){data={values:[42]};return 9;}"
          "try{data.values[0]=replace();}catch{errors++;}"
          "o={inner:{v:1}};function swap(){o.inner={v:42};return 0;}"
          "try{o.inner.v=swap();}catch{errors++;}"
          "after=data.values[0];kept=o.inner.v;"),0);
      check_equal(toad_script_get_num(ctx,"errors"),5.0);
      check_equal(toad_script_get_num(ctx,"hits"),0.0);
      check_equal(toad_script_get_num(ctx,"after"),42.0);
      check_equal(toad_script_get_num(ctx,"kept"),42.0);
      check_equal(toad_script_compile_ast(ctx,"x=map{};x?.child[0].n=3;"),-1);
    }

    it("keeps class field ownership and aliases across nested updates") {
      check_equal(toad_script_run(ctx,
          "class Holder{constructor(){this.data={values:[40]};}"
          "inc(){this.data.values[0]++;}}"
          "box=new Holder();aliases=[box];box.inc();aliases[0].data.values[0]+=1;"
          "out=box.data.values[0];"
          "class Pair{x:number=0;}pair=new Pair();set=[pair];set[0].x+=42;field=pair.x;"),0);
      check_equal(toad_script_get_num(ctx,"out"),42.0);
      check_equal(toad_script_get_num(ctx,"field"),42.0);
    }

    it("selects a property or index before side effects and never overwrites a replacement") {
      check_equal(toad_script_run(ctx,
          "const locked={n:1};m={n:0};a=[1];hits=0;failures=0;"
          "class Point{n=0;}p=new Point();"
          "function replace(){m={n:40};return 9;}"
          "function swapIndex(){a=[41];return 0;}"
          "function swapPoint(){p=new Point();p.n=42;return 1;}"),0);
      check_equal(toad_script_run(ctx,
          "try{locked.n=++hits;}catch{failures++;}"
          "try{m.n=replace();}catch{failures++;}"
          "try{a[swapIndex()]=++hits;}catch{failures++;}"
          "try{p.n=swapPoint();}catch{failures++;}"
          "mn=m.n;an=a[0];pn=p.n;"),0);
      check_equal(toad_script_get_num(ctx,"hits"),0.0);
      check_equal(toad_script_get_num(ctx,"failures"),4.0);
      check_equal(toad_script_get_num(ctx,"mn"),40.0);
      check_equal(toad_script_get_num(ctx,"an"),41.0);
      check_equal(toad_script_get_num(ctx,"pn"),42.0);
    }

    it("uses the same numeric rule for prefix and postfix updates on every receiver") {
      check_equal(toad_script_run(ctx,
          "text='a';m={n:'a'};a=['a'];o={s:['a']};errors=0;"
          "try{++text;}catch{errors++;}try{text++;}catch{errors++;}"
          "try{++m.n;}catch{errors++;}try{m.n++;}catch{errors++;}"
          "try{++a[0];}catch{errors++;}try{a[0]++;}catch{errors++;}"
          "try{++o.s[0];}catch{errors++;}try{o.s[0]++;}catch{errors++;}"
          "n=39;one=++n;a=[one];two=++a[0];m.n=two;three=++m.n;"),0);
      check_equal(toad_script_get_num(ctx,"errors"),8.0);
      check_equal(toad_script_get_num(ctx,"one"),40.0);
      check_equal(toad_script_get_num(ctx,"two"),41.0);
      check_equal(toad_script_get_num(ctx,"three"),42.0);
      check_equal(toad_script_get_str(ctx,"text"),"a");
    }

    it("snapshots destructuring inputs and later arguments before a default rebinds them") {
      check_equal(toad_script_run(ctx,
          "row={value:20};tail={value:21};"
          "function replace(){row={value:-1};tail={value:-1};return 1;}"
          "function read({first=replace(),value},...rest){return first+value+rest[0].value;}"
          "answer=read(row,tail);after=row.value+tail.value;"),0);
      check_equal(toad_script_get_num(ctx,"answer"),42.0);
      check_equal(toad_script_get_num(ctx,"after"),-2.0);
    }

    it("checks literal unions and narrows discriminated records across guards and switches") {
      check_equal(toad_script_run(ctx,
          "type Answer={kind:'ok';value:number}|{kind:'bad';message:string};"
          "function read(r:Answer):number{if(r.kind==='bad')return r.message.length;return r.value;}"
          "function check(r:Answer):number{switch(r.kind){case 'ok':return r.value;"
          "default:return r.message.length;}}"
          "const tag='ok';let row:Answer={kind:tag,value:40};"
          "answer=read(row)+check({kind:'bad',message:'xx'});"
          "type Flag={ok:true;n:number}|{ok:false;text:string};"
          "function parsed(r:Flag):number{return r.ok?r.n:r.text.length;}"
          "flag=parsed({ok:true,n:42});"
          "type State={id:1;v:number}|{id:-1;reason:string};"
          "function lookup(s:State):number{if(-1===s.id){return s.reason.length;}return s.v;}"
          "code=lookup({id:1,v:42});"),0);
      check_equal(toad_script_get_num(ctx,"answer"),42.0);
      check_equal(toad_script_get_num(ctx,"flag"),42.0);
      check_equal(toad_script_get_num(ctx,"code"),42.0);
      check_equal(toad_script_compile_ast(ctx,"let x:'yes'|'no'='other';"),-1);
      check_equal(toad_script_compile_ast(ctx,"let x:true=false;"),-1);
      check_equal(toad_script_compile_ast(ctx,"let x:1|2=3;"),-1);
      check_equal(toad_script_compile_ast(ctx,
          "type R={kind:'ok';v:number}|{kind:'bad';s:string};"
          "function wrong(r:R){if(r.kind==='ok')return r.s;return '';}"),-1);
    }

    it("keeps literal contracts alive and validates dynamic writes before committing them") {
      check_equal(toad_script_run(ctx,
          "type Result={kind:'ok';value:number}|{kind:'error';message:string};"
          "let r:Result={kind:'ok',value:40};let codes:(1|2)[]=[1,2];"
          "function tag(n:'\\u{1F600}'):number{return 2;}"),0);
      check_equal(toad_script_run(ctx,
          "errors=0;try{r.kind='error';}catch{errors++;}"
          "try{r['value']='wrong';}catch{errors++;}"
          "try{codes[0]=3;}catch{errors++;}try{codes.push(3);}catch{errors++;}"
          "try{tag('wrong');}catch{errors++;}"
          "status=r.kind;answer=r.value+tag('\\uD83D\\uDE00');sum=codes[0]+codes[1];"),0);
      check_equal(toad_script_get_num(ctx,"errors"),5.0);
      check_equal(toad_script_get_str(ctx,"status"),"ok");
      check_equal(toad_script_get_num(ctx,"answer"),42.0);
      check_equal(toad_script_get_num(ctx,"sum"),3.0);
    }

    it("widens mutable initializers and respects the last spread and nullable reads") {
      check_equal(toad_script_run(ctx,
          "let state='a';state='b';let active=false;active=true;"
          "let o={x:'stale',n:0};o.x='updated';o.n=1;"
          "let data={...o,x:42};let n:number=data.x;"
          "let other={x:0,...o};let text:string=other.x;"
          "let opts:{n?:number}={};let v:number=opts.n??n;"),0);
      check_equal(toad_script_get_num(ctx,"v"),42.0);
      check_equal(toad_script_get_str(ctx,"text"),"updated");
      check_equal(toad_script_compile_ast(ctx,"let p:{n?:number}={};let v:number=p.n;"),-1);
      check_equal(toad_script_compile_ast(ctx,
          "let p:{n:number}|null=null;let x:number=p?.n;"),-1);
    }

    it("binds object shorthand methods and preserves lexical this for returned arrows") {
      check_equal(toad_script_run(ctx,
          "let counter={n:39,inc(step:number=1,):number{this.n+=step;return this.n;},"
          "read(){return this.n;},later(){return ()=>this.n;},"
          "again(){return this.inc(1,);},get:function(){return this.n;}};"
          "copy=counter;first=counter.inc();later=counter.later();"
          "second=counter.again();last=counter.inc(1);"
          "out=counter.read();viaFn=counter.get();original=copy.read();"),0);
      check_equal(toad_script_get_num(ctx,"first"),40.0);
      check_equal(toad_script_get_num(ctx,"second"),41.0);
      check_equal(toad_script_get_num(ctx,"last"),42.0);
      check_equal(toad_script_get_num(ctx,"out"),42.0);
      check_equal(toad_script_get_num(ctx,"viaFn"),42.0);
      check_equal(toad_script_get_num(ctx,"original"),39.0);
      check_equal(toad_script_run(ctx,"after=later();detached=counter.read;"),0);
      check_equal(toad_script_get_num(ctx,"after"),42.0);
      check_equal(toad_script_run(ctx,"detached();"),-1);
    }

    it("preserves a selected method receiver through arguments and const access") {
      check_equal(toad_script_run(ctx,
          "const fixed={n:40,read(){return this.n;},write(){this.n=0;}};"
          "o={n:40,add(inc){return this.n+inc;}};"
          "function replace(){o={n:9};return 2;}"
          "value=o.add(replace());kept=o.n;locked=0;"
          "try{fixed.write();}catch{locked=1;}base=fixed.read();"
          "tmp=({n:41,read(){return this.n+1;}}).read();"),0);
      check_equal(toad_script_get_num(ctx,"value"),42.0);
      check_equal(toad_script_get_num(ctx,"kept"),9.0);
      check_equal(toad_script_get_num(ctx,"base"),40.0);
      check_equal(toad_script_get_num(ctx,"locked"),1.0);
      check_equal(toad_script_get_num(ctx,"tmp"),42.0);
    }

    it("checks object method types, local receiver updates and lexical arrow owners") {
      check_equal(toad_script_run(ctx,
          "function make(n){let obj={n,inc(){return ++this.n;},"
          "wrap(){return {n:0,read:()=>this.n};}};"
          "obj.inc();return obj.wrap();}wrapped=make(41);answer=wrapped.read();"),0);
      check_equal(toad_script_get_num(ctx,"answer"),42.0);
      check_equal(toad_script_compile_ast(ctx,
          "let obj={inc(step:number):number{return step+1;}};obj.inc('bad');"),-1);
      check_equal(toad_script_compile_ast(ctx,
          "let obj={bad():number{return 'bad';}};"),-1);
    }

    it("parses full single-statement branches and binds each else to the nearest if") {
      check_equal(toad_script_run(ctx,
          "flag=true;total=0;"
          "if(flag)total+=37;else total=99;"
          "if(flag)if(!flag)total=0;else total+=2;else total=5;"
          "if(!flag)total=0;else if(flag)total+=1;"
          "do total++;while(total<42);"
          "if(flag)name=total===42?'ok':'bad';"),0);
      check_equal(toad_script_get_num(ctx,"total"),42.0);
      check_equal(toad_script_get_str(ctx,"name"),"ok");
    }

    it("projects union branches through tuple, record, default and rest bindings") {
      check_equal(toad_script_run(ctx,
          "type Choice=[1,number]|[2,number];"
          "let [tag,n]:Choice=[1,40];let m:number=n;"
          "function read([k,v]:Choice):number{return k+v;}"
          "let [head,...tail]:[number,string,number]=[1,'x',1];"
          "let {kind,...payload}:{kind:string;n:number}={kind:'ok',n:40};"
          "let {x=1}:{x?:number}={};let extra:number=x;"
          "answer=read([2,40]);total=payload.n+extra+tail[1];"),0);
      check_equal(toad_script_get_num(ctx,"answer"),42.0);
      check_equal(toad_script_get_num(ctx,"total"),42.0);
      const char *bad[]={
          "let {x}:{x:number}|{x:string}={x:42};let b:boolean=x;",
          "let [x,y]:[1,number]|[2,string]=[1,42];let z:number=y;",
          "let {x}:{x?:number}={};let z:number=x;",
          "let {kind,...r}:{kind:number;n:number}={kind:1,n:42};let s:string=r.n;",
          "let [n,...tail]:[number,string]=[1,'x'];let wrong:number=tail[0];"};
      for(size_t i=0;i<sizeof(bad)/sizeof(bad[0]);++i) {
        check_equal(toad_script_compile_ast(ctx,bad[i]),-1);
        check_contains(toad_script_get_error(ctx),"Type error");
      }
    }

    it("keeps known function results and nullable calls in the static check") {
      check_equal(toad_script_run(ctx,
          "function id(n:number){return n;}"
          "function call(f:((n:number)=>number)|null):number{return f?.(42)??42;}"
          "let code:1|2=2;let value:number=id(code+40);answer=call(null);"),0);
      check_equal(toad_script_get_num(ctx,"answer"),42.0);
      check_equal(toad_script_get_num(ctx,"value"),42.0);
      check_equal(toad_script_compile_ast(ctx,
          "function f(x:number){return x;}let y:string=f(42);"),-1);
      check_equal(toad_script_compile_ast(ctx,
          "function f(g:((x:number)=>number)|null){return g?.('bad');}"),-1);
      check_equal(toad_script_compile_ast(ctx,
          "function f(g:((x:number)=>number)|null):number{return g?.(42);}"),-1);
      check_equal(toad_script_compile_ast(ctx,
          "let x:number=42;x?.();"),-1);
    }

    it("checks array unions as a batch and supports unconstrained generic containers") {
      check_equal(toad_script_run(ctx,
          "function edit<T>(x:T){x[0]=42;return x;}"
          "let arr:number[]|string[]=[];arr.push('a','b');"
          "let empty:number[]|string[]=[];errors=0;"
          "try{empty.push(1,'b');}catch{errors++;}"
          "try{arr.push('c',42);}catch{errors++;}"
          "size=arr.length+empty.length;answer=edit([1])[0];"),0);
      check_equal(toad_script_get_num(ctx,"answer"),42.0);
      check_equal(toad_script_get_num(ctx,"errors"),2.0);
      check_equal(toad_script_get_num(ctx,"size"),2.0);
    }

    it("retains exact integer element types in annotations across reads and iterations") {
      check_equal(toad_script_run(ctx,
          "let pair:[1,int64]=[1,41];let a:1=pair[0];let b:int64=pair[1];"
          "let nums:int64[]=[1,40];nums.push(1);let n:int64=nums[0];"
          "let [x,y]:[int64,int64]=[1,41];let z:int64=x;"
          "function read(v:int64[]):int64{return v[0];}"
          "let s:int64=0;for(let i of nums){s+=i;}let sum:int64=b+read([1]);"),0);
      check_equal(toad_script_get_num(ctx,"sum"),42.0);
      check_equal(toad_script_get_num(ctx,"s"),42.0);
      check_equal(toad_script_get_num(ctx,"z"),1.0);
    }

    it("collects suspended generator cycles and preserves independent live aliases") {
      check_equal(toad_script_run(ctx,
          "var closed=0;"
          "function make(n){let self=null;"
          "function* items(){try{let alias=self;yield n;yield alias===self?n+1:0;}finally{closed++;}}"
          "self=items();return self;}"
          "keep=make(41);alias=[keep,keep];a=keep.next().value;keep=null;"),0);
      check_equal(toad_script_compile_ast(ctx,
          "g=make(5);unused=make(6);v=g.next().value;g=null;unused=null;"),0);
      toad_script_memory_stats_t first,last;
      for (int i=0;i<4;++i) check_equal(toad_script_exec_ast(ctx),0);
      check_equal(toad_script_get_memory_stats(ctx,&first),0);
      for (int i=0;i<128;++i) check_equal(toad_script_exec_ast(ctx),0);
      check_equal(toad_script_get_memory_stats(ctx,&last),0);
      check_equal(last.context_bytes,first.context_bytes);
      check_equal(toad_script_run(ctx,
          "b=alias[0].next().value;before=closed;finished=alias[1].return(0).done;after=closed;"),0);
      check_equal(toad_script_get_num(ctx,"a"),41.0);
      check_equal(toad_script_get_num(ctx,"b"),42.0);
      check_equal(toad_script_get_num(ctx,"before"),0.0);
      check_equal(toad_script_get_num(ctx,"after"),1.0);
      check_equal(toad_script_get_num(ctx,"finished"),1.0);
    }

    it("destructures synchronous iterators lazily and closes after the requested prefix") {
      check_equal(toad_script_run(ctx,
          "steps=0;closed=0;function* source(){try{steps++;yield 40;steps++;yield 2;"
          "steps++;yield 12;}finally{closed++;}}"
          "let it=source();let [a,b]=it;answer=a+b;count=steps;done=it.next().done?1:0;"
          "let empty=source();empty.next();let []=empty;let {}={};"
          "function* more(){yield 1;yield 21;yield 21;return 100;}"
          "let [,head,...tail]=more();sum=head+tail[0];size=tail.length;"
          "function* nullable(){yield null;return 123;}"
          "let [x=99,y=42,...left]=nullable();fallback=x==null?y:0;length=left.length;"), 0);
      check_equal(toad_script_get_num(ctx, "answer"), 42.0);
      check_equal(toad_script_get_num(ctx, "count"), 2.0);
      check_equal(toad_script_get_num(ctx, "steps"), 3.0);
      check_equal(toad_script_get_num(ctx, "done"), 1.0);
      check_equal(toad_script_get_num(ctx, "closed"), 2.0);
      check_equal(toad_script_get_num(ctx, "sum"), 42.0);
      check_equal(toad_script_get_num(ctx, "size"), 1.0);
      check_equal(toad_script_get_num(ctx, "fallback"), 42.0);
      check_equal(toad_script_get_num(ctx, "length"), 0.0);
    }

    it("uses sequence element types, iterator parameters and UTF-8 positions in array patterns") {
      check_equal(toad_script_run_jit(ctx,
          "function* source():Generator<int64,string>{yield 40;return 'ignored';}"
          "let [x=0,y=2,...left]=source();let sum:int64=x+y;answer=sum;size=left.length;"
          "function* pair(){yield 40;yield 2;}function plus([a,b]){return a+b;}value=plus(pair());"
          "let [first,second,...tail]='\\u00e9abc';suffix=second+tail.join('');"
          "ok=first=='\\u00e9'?1:0;"
          "let [n,...ns]=set(40,2,2);fromSet=n+ns[0];unique=ns.length;"
          "let [v,...vs]=typed.i32([40,2]);fromTyped=v+vs[0];"), 0);
      check_equal(toad_script_get_num(ctx, "answer"), 42.0);
      check_equal(toad_script_get_num(ctx, "size"), 0.0);
      check_equal(toad_script_get_num(ctx, "value"), 42.0);
      check_equal(toad_script_get_num(ctx, "ok"), 1.0);
      check_equal(toad_script_get_str(ctx, "suffix"), "abc");
      check_equal(toad_script_get_num(ctx, "fromSet"), 42.0);
      check_equal(toad_script_get_num(ctx, "unique"), 1.0);
      check_equal(toad_script_get_num(ctx, "fromTyped"), 42.0);
      check_equal(toad_script_compile_ast(ctx,
          "function* bad():Generator<string>{yield 'oops';}let [s='x']=bad();let n:number=s;"), -1);
      check_contains(toad_script_get_error(ctx), "number");
      check_equal(toad_script_compile_ast(ctx,
          "async function* pending(){yield 42;}let [v]=pending();"), -1);
      check_contains(toad_script_get_error(ctx), "for await");
    }

    it("keeps optional pattern types on later writes and checks mixed defaults") {
      check_equal(toad_script_run(ctx,
          "function* none():Generator<number,string>{return 'ignored';}"
          "let [g,...tail]:Generator<number,string>=none();"
          "let [x,y]:[number,number?]=[1];let {z}:{z?:number}={};"
          "let [v]:string='';let [s,...chars]:string='abc';"
          "let [mixed='word']=none();let value:number|string=mixed;"), 0);
      check_equal(toad_script_run(ctx,
          "g=1;g=null;y=2;y=null;z=3;z=null;v='a';v=null;"
          "ok=g==null&&y==null&&z==null&&v==null?1:0;"
          "rejected=0;try{y='oops';}catch(e){rejected++;}"
          "try{chars.push(42);}catch(e){rejected++;}"
          "try{tail.push('oops');}catch(e){rejected++;}"
          "suffix=chars.join('');"), 0);
      check_equal(toad_script_get_num(ctx, "ok"), 1.0);
      check_equal(toad_script_get_num(ctx, "rejected"), 3.0);
      check_equal(toad_script_get_str(ctx, "suffix"), "bc");
      check_equal(toad_script_get_str(ctx, "value"), "word");
      check_equal(toad_script_compile_ast(ctx,
          "function* empty():Generator<number>{}let [v='word']=empty();let n:number=v;"), -1);
      check_contains(toad_script_get_error(ctx), "number");
      check_equal(toad_script_compile_ast(ctx, "let [s=42]:string='';"), -1);
      check_contains(toad_script_get_error(ctx), "string");
    }

    it("preserves pending errors, closes iterators and commits destructured assignments together") {
      check_equal(toad_script_run(ctx,
          "closed=0;function* bad(){try{yield 'bad';yield 40;}finally{closed++;throw 'cleanup';}}"
          "function* fail(){try{yield 40;throw 'source';}finally{closed++;}}"
          "function* end(){try{yield 42;yield 1;}finally{closed++;throw 'end';}}"
          "a=7;b=8;let v:number=9;"
          "try{[a,b]=fail();}catch(e){first=e;}"
          "try{[v]=bad();}catch(e){second=e;}"
          "try{[a]=end();}catch(e){third=e;}"
          "kept=v;"), 0);
      check_equal(toad_script_get_num(ctx, "a"), 7.0);
      check_equal(toad_script_get_num(ctx, "b"), 8.0);
      check_equal(toad_script_get_num(ctx, "kept"), 9.0);
      check_equal(toad_script_get_num(ctx, "closed"), 3.0);
      check_equal(toad_script_get_str(ctx, "first"), "source");
      check_contains(toad_script_get_str(ctx, "second"), "expects 'number'");
      check_equal(toad_script_get_str(ctx, "third"), "end");
    }

    it("resumes nested iterator patterns without consuming items twice or skipping finally") {
      check_equal(toad_script_run(ctx,
          "steps=0;closed=0;function* a(){try{steps++;yield {};steps++;yield 2;}finally{closed++;}}"
          "function* b(){try{yield a();yield 5;}finally{closed++;}}"
          "function* g(){let [[{x=yield 1},y],z]=b();return x+y+z;}"
          "it=g();first=it.next().value;before=steps;open=closed;"), 0);
      check_equal(toad_script_run(ctx,
          "answer=it.next(35).value;"
          "let drop=g();drop.next();forced=drop.return(42).value;"
          "let fail=g();fail.next();try{fail.throw('stop');}catch(e){why=e;}"), 0);
      check_equal(toad_script_get_num(ctx, "first"), 1.0);
      check_equal(toad_script_get_num(ctx, "before"), 1.0);
      check_equal(toad_script_get_num(ctx, "open"), 0.0);
      check_equal(toad_script_get_num(ctx, "answer"), 42.0);
      check_equal(toad_script_get_num(ctx, "forced"), 42.0);
      check_equal(toad_script_get_num(ctx, "steps"), 4.0);
      check_equal(toad_script_get_num(ctx, "closed"), 6.0);
      check_equal(toad_script_get_str(ctx, "why"), "stop");
    }

    it("reclaims dropped pattern iterators while a retained sibling can still resume") {
      check_equal(toad_script_run(ctx,
          "function* source(n){yield {read:()=>n};yield 2;}"
          "function* read(n){let [{v=yield 1,read:fn},extra]=source(n);return v+fn()+extra;}"
          "live=read(20);live.next();"), 0);
      check_equal(toad_script_compile_ast(ctx,
          "drop=read(2);drop.next();drop=null;"
          "stop=read(2);stop.next();stop.return(0);stop=null;"
          "run=read(2);run.next();result=run.next(38).value;run=null;"), 0);
      toad_script_memory_stats_t warm, end;
      for (int i = 0; i < 16; ++i) check_equal(toad_script_exec_ast(ctx), 0);
      check_equal(toad_script_get_memory_stats(ctx, &warm), 0);
      for (int i = 0; i < 1024; ++i) check_equal(toad_script_exec_ast(ctx), 0);
      check_equal(toad_script_get_memory_stats(ctx, &end), 0);
      if (end.context_bytes != warm.context_bytes)
        fprintf(stderr, "Pattern iterators retained %zu -> %zu bytes\n", warm.context_bytes, end.context_bytes);
      check_equal(end.context_bytes, warm.context_bytes);
      check_equal(toad_script_run(ctx, "answer=live.next(20).value;"), 0);
      check_equal(toad_script_get_num(ctx, "answer"), 42.0);
      check_equal(toad_script_get_num(ctx, "result"), 42.0);
    }

    it("reclaims saved generator operands and pending writes while a live sibling can resume") {
      check_equal(toad_script_run(ctx,
          "function make(n){let self=null;"
          "function* steps(){let values=[n];values[0]+="
          "((reply)=>self===null?0:reply)(yield 1);return values[0];}"
          "self=steps();return self;}"
          "function* join(){let prefix='left'+'-';return prefix+(yield 'ready');}"
          "live=make(40);first=live.next().value;word=join();word.next();"), 0);
      check_equal(toad_script_compile_ast(ctx,
          "temp=make(7);v=temp.next().value;temp=null;"
          "text=join();text.next();text=null;"
          "closed=make(2);closed.next();closed.return(0);closed=null;"), 0);
      toad_script_memory_stats_t warm, end;
      for (int i = 0; i < 16; ++i) check_equal(toad_script_exec_ast(ctx), 0);
      check_equal(toad_script_get_memory_stats(ctx, &warm), 0);
      for (int i = 0; i < 1024; ++i) check_equal(toad_script_exec_ast(ctx), 0);
      check_equal(toad_script_get_memory_stats(ctx, &end), 0);
      if (end.context_bytes != warm.context_bytes)
        fprintf(stderr, "Generator operands retained %zu -> %zu bytes\n",
                warm.context_bytes, end.context_bytes);
      check_equal(end.context_bytes, warm.context_bytes);
      check_equal(toad_script_run(ctx, "answer=live.next(2).value;result=word.next('right').value;"), 0);
      check_equal(toad_script_get_num(ctx, "first"), 1.0);
      check_equal(toad_script_get_num(ctx, "answer"), 42.0);
      check_equal(toad_script_get_str(ctx, "result"), "left-right");
    }

    it("reclaims closures retained only by suspended iterator frames") {
      check_equal(toad_script_run(ctx,
          "function start(n){let callbacks=[];"
          "function* steps(){for(let f of callbacks){yield f();yield f()+1;}}"
          "let g=steps();callbacks.push(()=>g===null?0:n);return g;}"
          "live=start(41);first=live.next().value;"),0);
      check_equal(toad_script_compile_ast(ctx,"temp=start(7);v=temp.next().value;temp=null;"),0);
      toad_script_memory_stats_t warm,end;
      for(int i=0;i<4;++i) check_equal(toad_script_exec_ast(ctx),0);
      check_equal(toad_script_get_memory_stats(ctx,&warm),0);
      for(int i=0;i<128;++i) check_equal(toad_script_exec_ast(ctx),0);
      check_equal(toad_script_get_memory_stats(ctx,&end),0);
      check_equal(end.context_bytes,warm.context_bytes);
      check_equal(toad_script_run(ctx,"second=live.next().value;live.return();"),0);
      check_equal(toad_script_get_num(ctx,"first"),41.0);
      check_equal(toad_script_get_num(ctx,"second"),42.0);
    }

    it("parses exponentiation, remainder and power assignments with numeric precedence") {
      check_equal(toad_script_run(ctx,
          "var n=17;n%=5;n**=3;var m=2;m^=4;"
          "var obj={v:20};obj.v%=6;obj.v**=3;"
          "var xs=[3,9];i=0;xs[i++]**=2;xs[i++]%=4;"
          "power=2**3**2;answer=n+m+obj.v+xs[0]+xs[1];"),0);
      check_equal(toad_script_get_num(ctx,"power"),512.0);
      check_equal(toad_script_get_num(ctx,"answer"),42.0);
      check_equal(toad_script_get_num(ctx,"i"),2.0);
    }

    it("skips logical assignments without rewriting a value or evaluating a right side") {
      check_equal(toad_script_run(ctx,
          "hits=0;function run(){++hits;return 42;}"
          "var a=0;var b=null;var f=false;var text='kept';"
          "zero=(a?" "?=run());first=(b?" "?=run());second=(b?" "?=run());"
          "f&&=run();text||=run();a||=run();b&&=run();"
          "const c=0;const options={v:'kept'};const xs=[1];"
          "c?" "?=run();options.v||=run();xs[0]||=run();"
          "left=null;right=null;left?" "?=right?" "?=42;"),0);
      check_equal(toad_script_get_num(ctx,"hits"),3.0);
      check_equal(toad_script_get_num(ctx,"zero"),0.0);
      check_equal(toad_script_get_num(ctx,"first"),42.0);
      check_equal(toad_script_get_num(ctx,"second"),42.0);
      check_equal(toad_script_get_num(ctx,"left"),42.0);
      check_equal(toad_script_get_num(ctx,"right"),42.0);
      check_equal(toad_script_get_str(ctx,"text"),"kept");
      check_equal(toad_script_compile_ast(ctx,"obj?.v||=1;"),-1);
      check_equal(toad_script_compile_ast(ctx,"[a,b]&&=[1,2];"),-1);
      check_equal(toad_script_compile_ast(ctx,"let x:number|null=null;x?" "?='bad';"),-1);
    }

    it("selects logical update receivers once across maps, indices, fields and suspension") {
      check_equal(toad_script_run(ctx,
          "var rows=[{v:null},{v:7}];var obj={};i=0;calls=0;"
          "function val(){calls++;return 42;}"
          "a=(rows[i++].v?" "?=val());b=(rows[i++].v||=val());"
          "obj.missing?" "?=val();obj.missing&&=0;c=obj.missing;"
          "class Slot{v=0;fill(){this.v||=42;return this.v;}}"
          "slot=new Slot();d=slot.fill();slot.v&&=43;updated=slot.v;"
          "function* gen(){let v=null;v?" "?=yield 1;v?" "?=yield 2;return v;}"
          "it=gen();it.next();last=it.next(42);finished=last.done;answer=last.value;"),0);
      check_equal(toad_script_get_num(ctx,"i"),2.0);
      check_equal(toad_script_get_num(ctx,"calls"),2.0);
      check_equal(toad_script_get_num(ctx,"a"),42.0);
      check_equal(toad_script_get_num(ctx,"b"),7.0);
      check_equal(toad_script_get_num(ctx,"c"),0.0);
      check_equal(toad_script_get_num(ctx,"d"),42.0);
      check_equal(toad_script_get_num(ctx,"updated"),43.0);
      check_equal(toad_script_get_num(ctx,"finished"),1.0);
      check_equal(toad_script_get_num(ctx,"answer"),42.0);
    }

    it("retains typed integer elements through yield, resume and final return") {
      check_equal(toad_script_run(ctx,
          "function* exchange():Generator<int64[],int64[],int64[]>{"
          "let reply=yield [1,2];let n:int64=reply[0];return [n,1];}"
          "it=exchange();first=it.next().value;let start:int64=first[0];"),0);
      check_equal(toad_script_run(ctx,
          "let reply=[41,1];last=it.next(reply).value;let n:int64=last[0];"
          "let answer:int64=start+n;"),0);
      check_equal(toad_script_get_num(ctx,"answer"),42.0);
    }

    it("keeps only unselected field contracts in typed object rest bindings") {
      check_equal(toad_script_run(ctx,
          "let {id,...tail}:{id:string,n:number,note?:string}={id:'k',n:41};"
          "tail={n:42};"),0);
      check_equal(toad_script_run(ctx,
          "errors=0;try{tail.n='bad';}catch{errors++;}"
          "try{tail={n:7,note:1};}catch{errors++;}"
          "answer=tail.n;"),0);
      check_equal(toad_script_get_num(ctx,"errors"),2.0);
      check_equal(toad_script_get_num(ctx,"answer"),42.0);
    }

    it("releases temporary payloads after writing captured strings and vectors") {
      toad_env_register_func(&ctx->env,"callArenaBytes",call_arena_bytes,NULL);
      check_equal(toad_script_run(ctx,
          "function write(){let s='';let xs=[];let read=()=>s.length+xs.length;"
          "var early=0;var late=0;"
          "for(var i=0;i<256;++i){s=repeat('x',1024);xs=[i,i+1,i+2];"
          "if(i==31)early=callArenaBytes();if(i==255)late=callArenaBytes();}"
          "return [late-early,read()];}"
          "r=write();growth=r[0];size=r[1];"),0);
      check_equal(toad_script_get_num(ctx,"size"),1027.0);
      double growth=toad_script_get_num(ctx,"growth");
      if (growth) fprintf(stderr,"Call arena grew by %.0f bytes\n",growth);
      check_equal(growth,0.0);
    }

    it("preserves the type of escaped ordinary, default and rest parameters") {
      check_equal(toad_script_run(ctx,
          "function bind(n:number,s:string='a',...items:number[]){"
          "return (v,t)=>{let failures=0;"
          "try{n=v;}catch{++failures;}try{s=t;}catch{++failures;}"
          "try{items.push(v);}catch{++failures;}return failures+n+items[0]+s.length;};}"
          "write=bind(18,'a',20);"),0);
      check_equal(toad_script_run(ctx,"answer=write('bad',1);"),0);
      check_equal(toad_script_get_num(ctx,"answer"),42.0);
    }

    it("narrows logical assignment results and checks future writes against the declaration") {
      check_equal(toad_script_run(ctx,
          "function width(x:string|null):number{x?" "?='ok';let length:number=x.length;"
          "x=null;x||='test';return length+x.length;}"
          "function ensure(x:number|null):number{if(x===null){x=36;}return x;}"
          "function nameLen(name:string|null):number{if(!name)return 0;return name.length;}"
          "let options:{n?:number}={};let xs:(number|null)[]=[null];"
          "let a:number=(options.n?" "?=ensure(null));let b:number=(xs[0]?" "?=width(null));"
          "answer=a+b+nameLen(null);"),0);
      check_equal(toad_script_get_num(ctx,"answer"),42.0);
      const char *invalid[]={
        "function f(x:string|null):number{x?" "?='x';x=null;return x.length;}",
        "function f(x:string|null):number{x?" "?='x';x=23;return 1;}",
        "function f(x:string|null):number{x&&='x';return x.length;}",
        "function f(x:string|null):number{return (x&&='x').length;}",
        "function f(x:string|null,flag:boolean){x?" "?='x';if(flag)x=null;return x.length;}",
        "function f(x:string|null,flag:boolean){if(flag)x?" "?='x';return x.length;}",
        "function f(x:string|null,flag:boolean){flag&&(x?" "?='x');return x.length;}"
      };
      for (size_t i=0;i<sizeof(invalid)/sizeof(invalid[0]);++i) {
        int rc=toad_script_compile_ast(ctx,invalid[i]);
        if (rc==0) fprintf(stderr,"Unsafe narrowing for %s\n",invalid[i]);
        check_equal(rc,-1);
      }
    }

    it("merges flow types without leaking local declarations or conditional writes") {
      check_equal(toad_script_run(ctx,
          "function reset(x:string|null,flag:boolean):number{"
          "if(flag){x='ab';}else{x='cd';}{let x:number=0;x++;}return x.length;}"
          "function update(x:string|number):number{"
          "if(typeof x==='string'){x=40;}return x;}"
          "answer=update('a')+reset(null,true);"),0);
      check_equal(toad_script_get_num(ctx,"answer"),42.0);
    }

    it("tracks zero-trip loops, exits, handlers and guaranteed cleanup in type flow") {
      check_equal(toad_script_run(ctx,
          "function measure(x:string|null):number{while(x!==null){return x.length;}return 0;}"
          "function recover(x:string|null):number{try{throw 1;}catch(x){var temp=x;}"
          "finally{x='ok';}return x.length;}"
          "function choose(x:string|null,n:number):number{"
          "switch(n){case 1:x='x';break;default:x='';}return x.length;}"
          "answer=measure('hi')+recover(null)+choose(null,1)+37;"),0);
      check_equal(toad_script_get_num(ctx,"answer"),42.0);
      const char *invalid[]={
        "function f(x:string|null,n:number){while(n-->0)x?" "?='x';return x.length;}",
        "function f(x:string|null,n:number){x='a';for(let i=0;i<n;++i)x=null;return x.length;}",
        "function f(x:string|null,ys:number[]){x='a';for(let n of ys)x=null;return x.length;}",
        "function f(x:string|null,n:number){x='a';switch(n){case 1:x=null;break;}return x.length;}",
        "function f(x:string|null,n:number){try{if(n)throw 1;x='x';}catch{}return x.length;}"
      };
      for (size_t i=0;i<sizeof(invalid)/sizeof(invalid[0]);++i) {
        int rc=toad_script_compile_ast(ctx,invalid[i]);
        if (rc==0) fprintf(stderr,"Missing control path for %s\n",invalid[i]);
        check_equal(rc,-1);
      }
    }

    it("checks as, satisfies and postfix non-null without erasing inferred fields") {
      check_equal(toad_script_run(ctx,
          "interface Quote {price:number;}type Info={code:string};"
          "let q={price:40,symbol:'AB'} satisfies Quote;let s:string=q.symbol;"
          "function read(v:unknown):number{return (v as Quote).price;}"
          "function length(x:string|null):number{return x!.length;}"
          "let answer:number=read(q) as number + length(s);"
          "let options:{f?:()=>number}={f:()=>42};other=options.f!();"
          "let as=1;let satisfies=2;sum=as+satisfies;"),0);
      check_equal(toad_script_get_num(ctx,"answer"),42.0);
      check_equal(toad_script_get_num(ctx,"other"),42.0);
      check_equal(toad_script_get_num(ctx,"sum"),3.0);
      check_equal(toad_script_compile_ast(ctx,"let x='bad' as number;"),-1);
      check_equal(toad_script_compile_ast(ctx,"let x={a:'s'} satisfies {a:number};"),-1);
      check_equal(toad_script_compile_ast(ctx,"let x=1 satisfies Missing;"),-1);
      check_equal(toad_script_compile_ast(ctx,"let x=null!;"),-1);
      check_equal(toad_script_compile_ast(ctx,"let x=42 as ;"),-1);
      check_equal(toad_script_compile_ast(ctx,
          "let x={a:42,b:'s'} satisfies {a:number};let z:number=x.b;"),-1);
    }

    it("enforces assertions once for unknown inputs, captured values and packed vectors") {
      check_equal(toad_script_run(ctx,
          "type Quote={n:number};calls=0;function get(x){++calls;return x;}"
          "function capture(v){return ()=>(v as Quote).n;}"
          "read=capture({n:41});let input=[1,2];"
          "let n:int64=(input as int64[])[0];"
          "function checked(v){return v satisfies Quote;}"
          "function present(v){return v!;}"),0);
      check_equal(toad_script_run(ctx,
          "errors=0;try{checked(get({n:'bad'}));}catch{++errors;}"
          "try{present(get(null));}catch{++errors;}"
          "try{capture(get({}))();}catch{++errors;}"
          "answer=read()+n;valid=present(0);"),0);
      check_equal(toad_script_get_num(ctx,"errors"),3.0);
      check_equal(toad_script_get_num(ctx,"calls"),3.0);
      check_equal(toad_script_get_num(ctx,"answer"),42.0);
      check_equal(toad_script_get_num(ctx,"valid"),0.0);
    }

    it("parses division after assertions and prefix not before a regular expression") {
      check_equal(toad_script_run(ctx,
          "let n:number|null=168;answer=n! / 2 / 2;ok=!/x/.test('ok');"
          "a=42\n!/x/.test('a');b=!!answer;"),0);
      check_equal(toad_script_get_num(ctx,"answer"),42.0);
      check_equal(toad_script_get_num(ctx,"ok"),1.0);
      check_equal(toad_script_get_num(ctx,"b"),1.0);
    }

    it("flattens by the requested depth and concatenates values without editing inputs") {
      check_equal(toad_script_run(ctx,
          "let nested=[[[1,2]],[],[[3]]];let deep=nested.flat(2);"
          "let one=nested.flat();let copy=nested.flat(0);"
          "depth=copy[0][0].length+one[0].length;"
          "mixed=deep.concat(4,[5,6],['a'],[[7,8]]);"
          "answer=deep.reduce((a,x)=>a+x,0)*7;empty=[].flat(500).length;"
          "tail=mixed[7][1];label=mixed[6];size=nested.length;"
          "numbers=[].concat([1,2,3],[4,5,6],7,8,9,10).join(',');"),0);
      check_equal(toad_script_get_num(ctx,"answer"),42.0);
      check_equal(toad_script_get_num(ctx,"depth"),4.0);
      check_equal(toad_script_get_num(ctx,"empty"),0.0);
      check_equal(toad_script_get_num(ctx,"tail"),8.0);
      check_equal(toad_script_get_str(ctx,"label"),"a");
      check_equal(toad_script_get_num(ctx,"size"),3.0);
      check_equal(toad_script_get_str(ctx,"numbers"),"1,2,3,4,5,6,7,8,9,10");
      check_equal(toad_script_run(ctx,"[1].flat(-1);"),-1);
      check_equal(toad_script_run(ctx,"[1].flat(1.5);"),-1);
      check_equal(toad_script_compile_ast(ctx,"let bad=[1].flat('deep');"),-1);
      check_equal(toad_script_compile_ast(ctx,"let bad:string[]=[[1]].flat();"),-1);
    }

    it("takes a stable flatMap snapshot and stops at the first callback error") {
      check_equal(toad_script_run(ctx,
          "var xs=[10,10];var calls=0;var fn=(x,i,src)=>{"
          "++calls;xs.push(100);fn=()=>[0];return [x,i+src.length];};"
          "r=xs.flatMap(fn);size=xs.length;out=r.join(',');"
          "mixed=[1,2,3].flatMap(x=>x===1?x:(x===2?[]:[[3]])).length;"
          "try{r=[1,2,3].flatMap(x=>{++calls;if(x===2)throw 42;return [x];});}"
          "catch(err){answer=err;}after=r.join(',');"),0);
      check_equal(toad_script_get_num(ctx,"answer"),42.0);
      check_equal(toad_script_get_num(ctx,"size"),4.0);
      check_equal(toad_script_get_num(ctx,"calls"),4.0);
      check_equal(toad_script_get_num(ctx,"mixed"),2.0);
      check_equal(toad_script_get_str(ctx,"out"),"10,2,10,3");
      check_equal(toad_script_get_str(ctx,"after"),"10,2,10,3");
      check_equal(toad_script_compile_ast(ctx,
          "let a:number[]=[1,2].flatMap(x=>['wrong']);"),-1);
    }

    it("visits tail predicates in reverse order and collects array keys, values and entries") {
      check_equal(toad_script_run(ctx,
          "let xs:number[]=[10,20,10,40];calls=0;"
          "found=xs.findLast((x,i,src)=>{++calls;return x+i===12&&src.length===4;});"
          "idx=xs.findLastIndex(x=>x===10);miss=xs.findLastIndex(x=>x===77);"
          "pos=xs.lastIndexOf(10,-3);absent=xs.lastIndexOf(10,-5);"
          "k=xs.keys().join('-');v=xs.values().toReversed().join('-');"
          "let answer:number=0;for(const [i,n] of xs.entries()){if(i===3)answer=n+idx;}"
          "before=xs[0];"),0);
      check_equal(toad_script_get_num(ctx,"answer"),42.0);
      check_equal(toad_script_get_num(ctx,"before"),10.0);
      check_equal(toad_script_get_num(ctx,"calls"),2.0);
      check_equal(toad_script_get_num(ctx,"found"),10.0);
      check_equal(toad_script_get_num(ctx,"pos"),0.0);
      check_equal(toad_script_get_num(ctx,"absent"),-1.0);
      check_equal(toad_script_get_num(ctx,"miss"),-1.0);
      check_equal(toad_script_get_str(ctx,"k"),"0-1-2-3");
      check_equal(toad_script_get_str(ctx,"v"),"40-10-20-10");
      check_equal(toad_script_compile_ast(ctx,"let a=[1].entries(2);"),-1);
      check_equal(toad_script_compile_ast(ctx,"let a=[1].findLast((x:string)=>true);"),-1);
    }

    it("preserves exact integers on slice, filter and callback output") {
      check_equal(toad_script_run(ctx,
          "let xs:int64[]=[1,20,40];let a:int64=xs.slice(1)[1];"
          "let b:int64=xs.filter(x=>x<2)[0];"
          "let c:int64=xs.map((x:int64):int64=>x)[0];"
          "let d:int64=[xs].flat()[0];let r:int64=xs.concat(xs)[3];"
          "let answer:int64=a+b+c+d-r;"),0);
      check_equal(toad_script_get_num(ctx,"answer"),42.0);
    }

    it("describes incompatible compound types and the first bad dynamic field") {
      check_equal(toad_script_compile_ast(ctx,
          "let xs:number[]=[1,2].flatMap(n=>['bad']);"),-1);
      check_contains(toad_script_get_error(ctx),"number[]");
      check_contains(toad_script_get_error(ctx),"string[]");
      check_equal(toad_script_compile_ast(ctx,
          "let record:{n:number;label?:string}={n:'bad'};"),-1);
      check_contains(toad_script_get_error(ctx),"n: number");
      check_equal(toad_script_run(ctx,
          "function loadRows(rows:{meta:{cost:number}}[]){return rows[0].meta.cost;}"),0);
      check_equal(toad_script_run(ctx,
          "loadRows([{meta:{cost:1}},{meta:{cost:'bad'}}]);"),-1);
      check_contains(toad_script_get_error(ctx),"[1].meta.cost");
      check_contains(toad_script_get_error(ctx),"number");
      check_contains(toad_script_get_error(ctx),"string");
      check_equal(toad_script_run(ctx,"loadRows([{meta:{}}]);"),-1);
      check_contains(toad_script_get_error(ctx),"[0].meta.cost");
      check_contains(toad_script_get_error(ctx),"missing");
      check_equal(toad_script_run(ctx,"answer=loadRows([{meta:{cost:42}}]);"),0);
      check_equal(toad_script_get_num(ctx,"answer"),42.0);
    }

    it("preserves readonly arrays, tuples and fields in copied runtime contracts") {
      check_equal(toad_script_run(ctx,
          "interface State{readonly id:number;names:readonly string[];readonly child:{n:number}}"
          "let state:State={id:7,names:['a'],child:{n:1}};state.child.n=8;"
          "let pair:readonly [number,string]=[9,'x'];let xs:ReadonlyArray<number>=[10];"
          "let fixed:Readonly<{sum:number}>={sum:7};"
          "let view=xs.slice();view.push(1);"
          "let frozen={counts:[1,2],tag:'ok'} as const;let label:'ok'=frozen.tag;"),0);
      check_equal(toad_script_run(ctx,
          "errors=0;try{state.id=1;}catch{errors++;}"
          "try{state.child={n:0};}catch{errors++;}"
          "try{state.names[0]='bad';}catch{errors++;}"
          "try{pair[1]='bad';}catch{errors++;}try{xs.push(0);}catch{errors++;}"
          "try{xs.pop();}catch{errors++;}try{xs[0]=0;}catch{errors++;}"
          "try{fixed.sum=0;}catch{errors++;}"
          "try{frozen.counts[0]=4;}catch{errors++;}"
          "try{frozen.tag='bad';}catch{errors++;}"
          "answer=state.id+state.child.n+pair[0]+xs[0]+fixed.sum+frozen.counts[0];"
          "text=state.names[0];count=view.length;"),0);
      check_equal(toad_script_get_num(ctx,"errors"),10.0);
      check_equal(toad_script_get_num(ctx,"answer"),42.0);
      check_equal(toad_script_get_str(ctx,"text"),"a");
      check_equal(toad_script_get_num(ctx,"count"),2.0);
    }

    it("rejects readonly writes during compilation while allowing binding replacement") {
      check_equal(toad_script_run(ctx,
          "type Row={readonly id:number;value:number};"
          "let row:Row={id:0,value:1};row={id:20,value:1};row.value=22;"
          "let xs:readonly number[]=[1];xs=[row.id,row.value];"
          "function add(x:ReadonlyArray<number>):number{return x.reduce((s,n)=>s+n,0);}"
          "answer=add(xs);let tag='ok' as const;let valid:'ok'=tag;"),0);
      check_equal(toad_script_get_num(ctx,"answer"),42.0);
      const char *invalid[]={
        "let xs:readonly number[]=[1];xs.push(2);",
        "let xs:ReadonlyArray<number>=[1];xs.pop();",
        "let t:readonly [string,number]=['a',2];t[1]++;",
        "let a:{readonly id:number}={id:1};a.id=2;",
        "interface P{readonly x:number}let p:P={x:1};p['x']=2;",
        "let a:Readonly<{id:number}>={id:1};a.id+=1;",
        "let a={x:{y:2}} as const;a.x.y=2;",
        "let xs=[1,2] as const;xs[0]=1;",
        "let n=1 as const;n=2;",
        "let xs:readonly number=1;",
        "let v=1;let y=v as const;",
        "let a:ReadonlyArray<string,number>=[];"
      };
      for (size_t i=0;i<sizeof(invalid)/sizeof(invalid[0]);++i) {
        int rc=toad_script_compile_ast(ctx,invalid[i]);
        if (rc==0) fprintf(stderr,"Unexpectedly accepted %s\n",invalid[i]);
        check_equal(rc,-1);
      }
    }

    it("copies Object keys, values and entries without depending on hash order") {
      check_equal(toad_script_run(ctx,
          "let src={left:{n:20},right:{n:22}};let rows=Object.entries(src);"
          "let copy=Object.fromEntries(rows);src.left.n=0;rows[0][1].n=0;"
          "let keys:string[]=Object.keys(copy);let vals=Object.values(copy);"
          "sum=vals.reduce((s,v)=>s+v.n,0);"
          "ok=keys.includes('left')&&keys.includes('right')&&Object.hasOwn(copy,'left')"
          "&&!Object.hasOwn(copy,'other')&&copy.entries().length===2;"
          "let out=Object.fromEntries([['key',1],['key',42]]);last=out.key;"
          "let xs=[40,2];let pairs=Object.entries(xs);joined=Object.keys(xs).join('/');"
          "numbers=Object.values(xs).reduce((s,n)=>s+n,0);"
          "valid=Object.hasOwn(xs,'1')&&!Object.hasOwn(xs,'01')&&pairs[1][0]==='1';"),0);
      check_equal(toad_script_get_num(ctx,"sum"),42.0);
      check_equal(toad_script_get_num(ctx,"last"),42.0);
      check_equal(toad_script_get_num(ctx,"numbers"),42.0);
      check_equal(toad_script_get_str(ctx,"joined"),"0/1");
      check_equal(toad_script_get_num(ctx,"ok"),1.0);
      check_equal(toad_script_get_num(ctx,"valid"),1.0);
    }

    it("collects iterables with Array.from and closes failed conversions exactly once") {
      check_equal(toad_script_run(ctx,
          "let closed=0;let calls=0;let errors=0;"
          "function* seq(){try{yield 19;yield 21;yield 1;}finally{closed++;}}"
          "function* pairs(){try{yield ['n',0];yield ['bad'];}finally{closed++;}}"
          "let xs=Array.from(seq(),(n,i)=>n+i);"
          "try{Array.from(seq(),x=>{calls++;if(x===21)throw 1;return x;});}catch{errors++;}"
          "try{Object.fromEntries(pairs());}catch{errors++;}"
          "let wide=Array.of(9007199254740993);"
          "let letters=Array.from('a\\u{1F30D}');"
          "sum=xs[0]+xs[1]+letters.length-1;"
          "ok=Array.isArray(xs)&&Array.isArray(wide)&&!Array.isArray('x')"
          "&&!Array.isArray({})&&wide[0]===9007199254740993&&letters[1].length===4;"),0);
      check_equal(toad_script_get_num(ctx,"sum"),42.0);
      check_equal(toad_script_get_num(ctx,"ok"),1.0);
      check_equal(toad_script_get_num(ctx,"calls"),2.0);
      check_equal(toad_script_get_num(ctx,"closed"),3.0);
      check_equal(toad_script_get_num(ctx,"errors"),2.0);
    }

    it("keeps long object keys distinct and enforces deletion contracts after a new run") {
      check_equal(toad_script_run(ctx,
          "let prefix=repeat('k',255);let longKey=prefix+'Z';let obj={};"
          "obj[prefix]=1;obj[longKey]=42;let first=obj.has(longKey);"
          "let gone=obj.delete(longKey);obj[longKey]=42;obj.delete(prefix);"
          "ok=first&&gone&&!obj.has(prefix)&&Object.hasOwn(obj,longKey);"
          "let locked:{readonly name?:string;id:number;note?:string}={name:'ok',id:42,note:'a'};"
          "const frozen={n:1};let target={value:1};"),0);
      check_equal(toad_script_run(ctx,
          "errors=0;try{locked.delete('name');}catch{errors++;}"
          "try{locked.delete('id');}catch{errors++;}"
          "try{frozen.delete('n');}catch{errors++;}locked.delete('note');"
          "function swap(){target={value:42};return 'value';}"
          "try{target.delete(swap());}catch{errors++;}"
          "kept=locked.id===42&&locked.name==='ok'&&!locked.has('note')&&target.value===42;"
          "answer=obj[longKey];"),0);
      check_equal(toad_script_get_num(ctx,"errors"),4.0);
      check_equal(toad_script_get_num(ctx,"ok"),1.0);
      check_equal(toad_script_get_num(ctx,"kept"),1.0);
      check_equal(toad_script_get_num(ctx,"answer"),42.0);
    }

    it("checks object and array helper arguments and respects local names") {
      check_equal(toad_script_run(ctx,
          "function f(){let Array={isArray(x){return 20;}};let Object={keys(x){return 22;}};"
          "return Array.isArray(null)+Object.keys(null);}answer=f();"
          "depth=[[[[[[[[[[[42]]]]]]]]]]].flat(200)[0];"),0);
      check_equal(toad_script_get_num(ctx,"answer"),42.0);
      check_equal(toad_script_get_num(ctx,"depth"),42.0);
      check_equal(toad_script_run(ctx,
          "errors=0;try{Object.fromEntries(3);}catch{errors++;}"
          "try{Object.keys(null);}catch{errors++;}try{Object.hasOwn({});}catch{errors++;}"
          "try{Array.from(42);}catch{errors++;}try{Array.from([1],false);}catch{errors++;}"),0);
      check_equal(toad_script_get_num(ctx,"errors"),5.0);
      const char *invalid[]={
        "let n:number=Object.keys({x:1})[0];",
        "let b:string=Array.isArray([]);",
        "Array.from([1,2],(x:string)=>x);",
        "let n:number=Array.from('x')[0];",
        "let x=Object.fromEntries(3);",
        "let x=Object.keys(null);",
        "let x=Object.hasOwn({});",
        "let a:{id:number}={id:42};a.delete('id');",
        "let a:{readonly tag?:string}={};a.delete('tag');"
      };
      for(size_t i=0;i<sizeof(invalid)/sizeof(invalid[0]);++i) {
        int rc=toad_script_compile_ast(ctx,invalid[i]);
        if(rc==0) fprintf(stderr,"Unexpectedly accepted %s\n",invalid[i]);
        check_equal(rc,-1);
      }
    }

    it("returns stable sorted copies for numbers, strings and keyed rows") {
      check_equal(toad_script_run(ctx,
          "let xs:readonly number[]=[9,2,10,2];"
          "asc=xs.sort().join('/');desc=xs.toSorted((a,b)=>b-a).join('/');"
          "source=xs.join('/');names=['b','ab','a','aa'].sort().join('/');"
          "let rows=[{k:2,id:'a'},{k:1,id:'b'},{k:2,id:'c'},{k:1,id:'d'}];"
          "order=rows.sort((a,b)=>a.k-b.k).map(x=>x.id).join('');"
          "let exact=Array.of(9007199254740993,9007199254740992.0,9007199254740991);"
          "let sorted=sort(exact);wide=sorted[2]===9007199254740993&&sorted[1]===9007199254740992;"
          "empty=[].toSorted().length;one=sort([42])[0];"
          "i=xs.indexOf(2,2);j=xs.indexOf(2,-1);missing=xs.indexOf(2,99);"),0);
      check_equal(toad_script_get_str(ctx,"asc"),"2/2/9/10");
      check_equal(toad_script_get_str(ctx,"desc"),"10/9/2/2");
      check_equal(toad_script_get_str(ctx,"source"),"9/2/10/2");
      check_equal(toad_script_get_str(ctx,"names"),"a/aa/ab/b");
      check_equal(toad_script_get_str(ctx,"order"),"bdac");
      check_equal(toad_script_get_num(ctx,"wide"),1.0);
      check_equal(toad_script_get_num(ctx,"empty"),0.0);
      check_equal(toad_script_get_num(ctx,"one"),42.0);
      check_equal(toad_script_get_num(ctx,"i"),3.0);
      check_equal(toad_script_get_num(ctx,"j"),3.0);
      check_equal(toad_script_get_num(ctx,"missing"),-1.0);
    }

    it("pins the comparison function and values and stops sorting on a failed comparison") {
      check_equal(toad_script_run(ctx,
          "let xs=[3,1,2];let compare=(a,b)=>{xs=[42];compare=()=>0;return a-b;};"
          "order=xs.sort(compare).join('');current=xs[0];"
          "let calls=0;let errors=0;"
          "try{[3,2,1].sort((a,b)=>{calls++;throw 'stop';});}catch{errors++;}"
          "try{[1,'x'].toSorted();}catch{errors++;}"
          "function unknown(v){return v;}"
          "try{[1,2].sort(()=>unknown('wrong'));}catch{errors++;}"),0);
      check_equal(toad_script_get_str(ctx,"order"),"123");
      check_equal(toad_script_get_num(ctx,"current"),42.0);
      check_equal(toad_script_get_num(ctx,"calls"),1.0);
      check_equal(toad_script_get_num(ctx,"errors"),3.0);
      check_equal(toad_script_compile_ast(ctx,"let bad=[1,2].sort((x,y)=>'x');"),-1);
      check_equal(toad_script_compile_ast(ctx,"let bad=[1,2].toSorted((x:string,y:string)=>1);"),-1);
      check_equal(toad_script_compile_ast(ctx,"let bad=[1,2].sort(false);"),-1);
      check_equal(toad_script_compile_ast(ctx,"let bad=[1,2].indexOf(2,'0');"),-1);
    }

    it("inlines const enum members before hoisted calls and keeps contracts across plans") {
      check_equal(toad_script_run(ctx,
          "const direct=State.Done;const enum State{Start=-1,Idle,Waiting=40,Ready,Done,Alias=Done,}"
          "const enum Unit{Day='day',Hour='h',Token='A\\0Z'}"
          "let end:State.Done=State['Alias'];let step:State=State.Idle;"
          "let key:keyof typeof Unit='Day';let tag:(typeof Unit)['Day']=Unit.Day;"
          "function read(s:State=State.Done):State{return s;}"
          "function* sequence(){yield State.Ready;return Unit['Hour'];}"
          "function save(){const enum Kind{Label='retained'}return ()=>Kind.Label;}"
          "saved=save();it=sequence();answer=direct+step;checkKey=key;label=tag;"
          "alias=end;token=()=>Unit.Token;"), 0);
      check_equal(toad_script_run(ctx,
          "errors=0;try{step=43;}catch{errors++;}try{read(-2);}catch{errors++;}"
          "fromCall=read();text=saved();first=it.next().value;second=it.next().value;"
          "payload=token()==='A\\0Z';"), 0);
      check_equal(toad_script_get_num(ctx, "answer"), 42.0);
      check_equal(toad_script_get_num(ctx, "alias"), 42.0);
      check_equal(toad_script_get_num(ctx, "fromCall"), 42.0);
      check_equal(toad_script_get_num(ctx, "errors"), 2.0);
      check_equal(toad_script_get_num(ctx, "first"), 41.0);
      check_equal(toad_script_get_num(ctx, "payload"), 1.0);
      check_equal(toad_script_get_str(ctx, "second"), "h");
      check_equal(toad_script_get_str(ctx, "checkKey"), "Day");
      check_equal(toad_script_get_str(ctx, "label"), "day");
      check_equal(toad_script_get_str(ctx, "text"), "retained");
    }

    it("respects shadows of const enums in closures, destructuring and uninitialized bindings") {
      check_equal(toad_script_compile_ast(ctx,
          "const enum X{V=0}const enum=42;regular=enum;"
          "function read(X:{V:number}):number{return X.V;}"
          "function local(){const enum X{V=2}return X.V;}"
          "function later(){function get(){return X.V;}let X={V:42};return get();}"
          "function hoisted(){function get(){return X.V;}if(true){var X={V:42};}return get();}"
          "answer=read({V:40})+local()+X.V;late=later();early=hoisted();"
          "errors=0;try{val=X.V;let X={V:0};}catch{errors++;}"
          "try{val=X.V;let {X}={X:{V:0}};}catch{errors++;}"
          "sum=0;for(let X of [{V:40},{V:2}]){sum+=X.V;}"), 0);
      for (int n = 0; n < 8; ++n) {
        check_equal(toad_script_exec_ast(ctx), 0);
        check_equal(toad_script_get_num(ctx, "answer"), 42.0);
        check_equal(toad_script_get_num(ctx, "regular"), 42.0);
        check_equal(toad_script_get_num(ctx, "late"), 42.0);
        check_equal(toad_script_get_num(ctx, "early"), 42.0);
        check_equal(toad_script_get_num(ctx, "sum"), 42.0);
        check_equal(toad_script_get_num(ctx, "errors"), 2.0);
      }
    }

    it("requires a declared literal member and rejects runtime operations on a const enum") {
      const char *invalid[] = {
        "const enum Kind{A=42}let saved=Kind;",
        "const enum Kind{A=42}let x=Kind[42];",
        "const enum Kind{A=42}const k='A';let x=Kind[k];",
        "const enum Kind{A=42}let x=Kind.Missing;",
        "const enum Kind{A=42}let x=Kind['A\\0B'];",
        "const enum Kind{A=42}let x:Kind=41;",
        "const enum Kind{A=42}let k:keyof typeof Kind='42';",
        "const enum Kind{A=42}Kind.A=42;",
        "const enum Kind{A=42}Kind['A']++;",
        "const enum Kind{A=42}Kind={A:42};",
        "const enum Kind{A=42};[Kind]=[1];",
        "const enum Kind{A=42}for(Kind of [1]){}",
        "const enum Kind{A=42}Kind();",
        "const enum Kind{A=42}new Kind();",
        "let Kind=1;const enum Kind{A=42}",
        "const enum Kind{A=42}let {Kind}={Kind:1};",
        "const enum Kind{A=42,A=41}",
        "const enum Kind{A='x',B}",
        "const enum Kind{A=9223372036854775807,B}",
        "const enum Kind{A=Missing}"
      };
      for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
        check_equal(toad_script_compile_ast(ctx, invalid[i]), -1);
        check_not_null(toad_script_get_error(ctx));
      }
    }

    it("checks numeric and string enums as both types and copied values") {
      check_equal(toad_script_run(ctx,
          "enum State{Start=-1,Idle,Waiting=40,Ready,Done,Complete=Done,}"
          "enum Unit{Day='day',Hour='h'}"
          "let end:State.Done=State.Complete;let stage:State=State.Idle;"
          "function read(u:Unit):number{return u===Unit.Day?State.Done:0;}"
          "saved=()=>State[end];alias=State;answer=read(Unit.Day);"
          "ok=State[0]==='Idle'&&State[-1]==='Start'&&State[40]==='Waiting'&&State[77]===null;"),0);
      check_equal(toad_script_run(ctx,
          "errors=0;try{stage=43;}catch{errors++;}try{alias.Done=0;}catch{errors++;}"
          "try{alias[42]='bad';}catch{errors++;}try{alias.delete('Idle');}catch{errors++;}"
          "try{read('week');}catch{errors++;}text=saved();reverse=alias[42];"),0);
      check_equal(toad_script_get_num(ctx,"errors"),5.0);
      check_equal(toad_script_get_num(ctx,"answer"),42.0);
      check_equal(toad_script_get_num(ctx,"ok"),1.0);
      check_equal(toad_script_get_str(ctx,"text"),"Complete");
      check_equal(toad_script_get_str(ctx,"reverse"),"Complete");
    }

    it("rejects unknown enum members, bad initializers and implicit overflow before execution") {
      const char *invalid[]={
        "enum State{A,B}let s:State=2;",
        "enum State{A,B}let s:State.A=State.B;",
        "enum Unit{Day='d'}let u:Unit='w';",
        "enum State{A,B}State.B=1;",
        "enum State{A,A}",
        "enum State{A='x',B}",
        "enum State{A=9223372036854775807,B}",
        "enum State{A=Unknown}",
        "enum State{A}let m:State.Missing=0;",
        "enum State{A}type State=number;",
        "enum State{A}let state=State.B;"
      };
      for (size_t i=0;i<sizeof(invalid)/sizeof(invalid[0]);++i) {
        int rc=toad_script_compile_ast(ctx,invalid[i]);
        if(rc==0) fprintf(stderr,"Unexpectedly accepted %s\n",invalid[i]);
        check_equal(rc,-1);
      }
      check_equal(toad_script_compile_ast(ctx,"enum Item{A=3,B=5}let n:Item=4;"),-1);
      check_not_null(strstr(toad_script_get_error(ctx),"3 | 5"));
    }

    it("inherits structural fields across interfaces and preserves runtime checks") {
      check_equal(toad_script_run(ctx,
          "interface Base{readonly id:number}interface Named extends Base{name:string}"
          "interface Amount extends Base{fee?:number}interface Row extends Named,Amount{value:number}"
          "let row:Row={id:20,name:'item',value:22};"
          "function read(x:Row):number{return x.id+x.value+(x.fee??0);}"
          "class Entry implements Base{constructor(public readonly id:number){}}"
          "let base:Base=new Entry(20);answer=read(row);"),0);
      check_equal(toad_script_run(ctx,
          "errors=0;try{row={name:'incomplete',value:42};}catch{errors++;}"
          "try{row.id=0;}catch{errors++;}try{row.fee='bad';}catch{errors++;}"
          "try{read({value:0});}catch{errors++;}checkId=base.id;"),0);
      check_equal(toad_script_get_num(ctx,"answer"),42.0);
      check_equal(toad_script_get_num(ctx,"errors"),4.0);
      check_equal(toad_script_get_num(ctx,"checkId"),20.0);
      const char *invalid[]={
        "interface A{id:number}interface B extends A{n:number}let x:B={n:42};",
        "interface A{x:number}interface B extends A{x:string}",
        "interface A{x:number}interface B extends A{x?:number}",
        "interface A{x:number}interface B{x:string}interface C extends A,B{}",
        "interface A extends B{}interface B extends A{}",
        "interface A{readonly x:number}interface B extends A{}let v:B={x:0};v.x=1;"
      };
      for(size_t i=0;i<sizeof(invalid)/sizeof(invalid[0]);++i) {
        int rc=toad_script_compile_ast(ctx,invalid[i]);
        if(rc==0) fprintf(stderr,"Unexpectedly accepted %s\n",invalid[i]);
        check_equal(rc,-1);
      }
    }

    it("keeps same-prefix bindings distinct through table growth and lexical shadowing") {
      check_equal(toad_script_run(ctx,
          "let base=40;const bias=2;let sum=()=>base+bias;baLeft=0;baRight=0;"),0);
      toad_script_compiled_t *plan = toad_script_compile(ctx,
          "baLeft+=1;baRight+=2;total=baLeft+baRight+sum();"
          "{let base=7;localValue=base+sum();}");
      check_not_null(plan);
      for (int i=1; i<=128; ++i) {
        char name[32];
        snprintf(name,sizeof(name),"extra%d",i);
        toad_script_bind_num(ctx,name,i);
        check_equal(toad_script_exec(ctx,plan),0);
        check_equal(toad_script_get_num(ctx,"total"),42.0+3*i);
        check_equal(toad_script_get_num(ctx,"localValue"),49.0);
        check_equal(toad_script_get_num(ctx,name),(double)i);
      }
      toad_script_compiled_free(plan);
      toad_script_bind_num(ctx,"bias",99);
      check_not_null(strstr(toad_script_get_error(ctx),"constant"));
      check_equal(toad_script_run(ctx,"base=50;latest=sum();"),0);
      check_equal(toad_script_get_num(ctx,"latest"),52.0);
    }

    it("substitutes constrained interfaces and inherited records in nested calls") {
      check_equal(toad_script_run(ctx,
          "interface Box<T>{readonly value:T;}"
          "interface Pair<T extends number> extends Box<T>{extra:T;}"
          "interface Entry{id:number}interface Row<T extends Entry>{data:T;}"
          "let row:Row<{id:number}>={data:{id:40}};"
          "function unwrap<T>(x:Box<T>):T{return x.value;}"
          "let p:Pair<number>={value:row.data.id,extra:2};"
          "let text:Box<Box<string>>={value:{value:'yes'}};"
          "result=unwrap(p)+p.extra;label=unwrap(unwrap(text));"),0);
      check_equal(toad_script_get_num(ctx,"result"),42.0);
      check_equal(toad_script_get_str(ctx,"label"),"yes");
      check_equal(toad_script_run(ctx,
          "errors=0;try{p.value=8;}catch{errors++;}"
          "try{p.extra='bad';}catch{errors++;}"
          "try{text={value:{value:0}};}catch{errors++;}"),0);
      check_equal(toad_script_get_num(ctx,"errors"),3.0);
      const char *invalid[]={
        "interface I<T>{x:T}let a:I={x:42};",
        "interface I<T>{x:T}let a:I<number,string>={x:42};",
        "interface I<T>{x:T}let a:I<number>={x:'bad'};",
        "interface I<T extends number>{x:T}let a:I<string>={x:'bad'};",
        "interface I<T>{x:T}interface Child extends I{n:number}",
        "interface I<T>{x:T}interface Child extends I<number>{x:string}",
        "interface I<T> extends I<T>{value:T}",
        "interface I<T>{x:T}class C implements I<number,number>{x=42;}",
        "interface I<T>{x:T}let ok:I<number>={x:42};let leaked:T=0;",
        "interface I<T,T>{x:T}"
      };
      for(size_t i=0;i<sizeof(invalid)/sizeof(invalid[0]);++i) {
        int rc=toad_script_compile_ast(ctx,invalid[i]);
        if(rc==0) fprintf(stderr,"Unexpectedly accepted %s\n",invalid[i]);
        check_equal(rc,-1);
      }
    }

    it("checks the public instance shape after the derived constructor returns") {
      check_equal(toad_script_run(ctx,
          "interface Box<T>{value:T; extra?:number; show?():string;}"
          "class Good implements Box<number>{constructor(n:number){this.value=n;}}"
          "class Child extends Good{constructor(){super(42);}}"
          "class Missing implements Box<number>{}"
          "class Wrong implements Box<number>{value='bad';}"
          "class Hidden{private value:number=1;}"
          "interface Reader{read():number;}class Secret{protected read(){return 1;}}"
          "class Pass implements Reader{read():number{return 42;}}"
          "let x:Box<number>=new Child();let reader:Reader=new Pass();"
          "errors=0;try{new Missing();}catch{errors++;}"
          "try{new Wrong();}catch{errors++;}"
          "try{let hidden:Box<number>=new Hidden();}catch{errors++;}"
          "try{let secret:Reader=new Secret();}catch{errors++;}"
          "value=x.value;answer=reader.read();"),0);
      check_equal(toad_script_get_num(ctx,"errors"),4.0);
      check_equal(toad_script_get_num(ctx,"value"),42.0);
      check_equal(toad_script_get_num(ctx,"answer"),42.0);
      check_equal(toad_script_run(ctx,
          "bad=0;g=new Good(40);try{g.value='no';}catch{bad++;}kept=g.value;"),0);
      check_equal(toad_script_get_num(ctx,"bad"),1.0);
      check_equal(toad_script_get_num(ctx,"kept"),40.0);
    }

    it("matches public overloads by argument tags and callable contracts") {
      check_equal(toad_script_run(ctx,
          "interface Reader{read(t:string):string;read(t:number):number;}"
          "class Read implements Reader{read(t:number):number{return t+1;}"
          "read(t:string):string{return t+'!';}}"
          "let r:Reader=new Read();let label:string=r.read('hi');"
          "let value:number=r.read(41);"
          "class Tags{tag(n:number){return 10;}tag(n:int64){return 20;}"
          "tag(b:boolean){return 12;}}let t=new Tags();"
          "sum=t.tag(3.14)+t.tag(1)+t.tag(true);"),0);
      check_equal(toad_script_get_num(ctx,"sum"),42.0);
      check_equal(toad_script_get_num(ctx,"value"),42.0);
      check_equal(toad_script_get_str(ctx,"label"),"hi!");
      check_equal(toad_script_compile_ast(ctx,
          "interface F{f(t:string):string;f(t:number):number;}"
          "function bad(a:F){a.f(true);}"),-1);
      check_not_null(strstr(toad_script_get_error(ctx),"No overload"));
      check_equal(toad_script_run(ctx,
          "interface Convert<T>{apply(t:T):T;}"
          "class WrongParam implements Convert<number>{apply(t:string):number{return 42;}}"
          "class WrongReturn implements Convert<number>{apply(t:number):string{return 'bad';}}"
          "class Good implements Convert<number>{apply(t:number):number{return t;}}"
          "function input():any{return (n:string):string=>n;}"
          "misses=0;try{new WrongParam();}catch{misses++;}"
          "try{new WrongReturn();}catch{misses++;}"
          "try{let c:Convert<number>={apply:input()};}catch{misses++;}"
          "ok=new Good().apply(42);"),0);
      check_equal(toad_script_get_num(ctx,"misses"),3.0);
      check_equal(toad_script_get_num(ctx,"ok"),42.0);
    }

    it("keeps long overload keys distinct even beyond the inline lookup buffer") {
      const char *name="long_named_method_with_"
          "abcdefghijklmnopqrstuvwxyzabcdefghijklmnopqrstuvwxyz"
          "abcdefghijklmnopqrstuvwxyzabcdefghijklmnopqrstuvwxyz";
      char code[1024];
      int n=snprintf(code,sizeof(code),
          "class LongNames{%s(s:string){return 42;}%s(n:number){return 0;}}"
          "longResult=new LongNames().%s('ok');",name,name,name);
      check_true(n>0 && (size_t)n<sizeof(code));
      check_equal(toad_script_run(ctx,code),0);
      check_equal(toad_script_get_num(ctx,"longResult"),42.0);
    }

    it("intersects records before unions and preserves required, nested and readonly fields") {
      check_equal(toad_script_run(ctx,
          "type WithId<T>=T&{readonly id:number};"
          "type Ok={kind:'ok';payload:{n:number};fee?:number};"
          "type Row=WithId<Ok&{payload:{extra:number};fee:2}>|{kind:'error';msg:string};"
          "function cost(x:Row):number{if(x.kind==='error')return 0;"
          "return x.payload.n+x.payload.extra+x.fee;}"
          "let row:Row={kind:'ok',id:7,payload:{n:39,extra:1},fee:2};"
          "answer=cost(row);let key:keyof Extract<Row,{kind:'ok'}>='fee';"
          "let value:({kind:'ok';n:number}|{kind:'error'})&{fee:number}={kind:'ok',n:40,fee:2};"
          "function read(x:typeof value):number{if(x.kind==='error')return 0;return x.n+x.fee;}"
          "distributed=read(value);"), 0);
      check_equal(toad_script_get_num(ctx, "answer"), 42.0);
      check_equal(toad_script_get_num(ctx, "distributed"), 42.0);
      check_equal(toad_script_run(ctx,
          "errors=0;try{row.id=1;}catch{errors++;}try{row.payload.n='bad';}catch{errors++;}"
          "try{row.fee=0;}catch{errors++;}again=cost(row);"), 0);
      check_equal(toad_script_get_num(ctx, "errors"), 3.0);
      check_equal(toad_script_get_num(ctx, "again"), 42.0);
    }

    it("distributes union utilities and validates concrete values without evaluating type queries") {
      check_equal(toad_script_run(ctx,
          "type Result={kind:'ok';value:number}|{kind:'error';reason:string}|null;"
          "type Success<T>=Extract<NonNullable<T>,{kind:'ok'}>;"
          "type Other=Exclude<Result,Success<Result>|null>;"
          "let x:Success<Result>={kind:'ok',value:40};"
          "let y:Other={kind:'error',reason:'xx'};"
          "let fee:Awaited<Promise<Promise<number>>|null>=y.reason.length;"
          "let tag:Exclude<'a'|'b'|'c','a'|'c'>='b';"
          "let n:Extract<1|2|3,2|3>=2;answer=x.value+(fee??0);"
          "function input():any{return null;}errors=0;"
          "try{let bad:NonNullable<Result>=input();}catch{errors++;}"), 0);
      check_equal(toad_script_get_num(ctx, "answer"), 42.0);
      check_equal(toad_script_get_num(ctx, "errors"), 1.0);
      check_equal(toad_script_get_str(ctx, "tag"), "b");
    }

    it("reflects results, constraints and optional or rest parameters of known callables") {
      check_equal(toad_script_run(ctx,
          "calls=0;function sum(a:number,b:number=2,...more:number[]):number{"
          "calls++;return a+b+more.reduce((s,n)=>s+n,0);}"
          "type Args=Parameters<typeof sum>;type Out=ReturnType<typeof sum>;"
          "let a:Args=[40];let b:Args=[10,12,20];before=calls;"
          "let x:Out=sum(...a);let y:Out=sum(...b);"
          "type Fn=(n:number,x?:number)=>number;let p:Parameters<Fn>=[42];"
          "function id<T>(x:T):T{return x;}let anyArgs:Parameters<typeof id>=['ok'];"
          "let anyResult:ReturnType<typeof id>=42;"
          "function limited<T extends number>(x:T):T{return x;}"
          "let z:ReturnType<typeof limited>=42;"), 0);
      check_equal(toad_script_get_num(ctx, "before"), 0.0);
      check_equal(toad_script_get_num(ctx, "calls"), 2.0);
      check_equal(toad_script_get_num(ctx, "x"), 42.0);
      check_equal(toad_script_get_num(ctx, "y"), 42.0);
      check_equal(toad_script_get_num(ctx, "z"), 42.0);
    }

    it("retains optional tuple positions and distinguishes absence from an ordinary bounds error") {
      check_equal(toad_script_run(ctx,
          "type Point<T>=[x:T,delta?:number];let p:Point<int64>=[40];"
          "let [x,d=2]:Point<int64>=p;total=x+d;exact=is_int64(x);"
          "let opt:Point<int64>[1]=p[1];empty=opt===null;"
          "function pair():[number,string?]{return [42];}"
          "missing=pair()[1]===null;function sum(a:number,b:number=2){return a+b;}"
          "spread=sum(...p);let [head,...tail]:[number,number?,...string[]]=[1];"
          "noTail=tail[0]===null;"),0);
      check_equal(toad_script_get_num(ctx,"total"),42.0);
      check_equal(toad_script_get_num(ctx,"exact"),1.0);
      check_equal(toad_script_get_num(ctx,"empty"),1.0);
      check_equal(toad_script_get_num(ctx,"missing"),1.0);
      check_equal(toad_script_get_num(ctx,"spread"),42.0);
      check_equal(toad_script_get_num(ctx,"noTail"),1.0);
      check_equal(toad_script_run_jit(ctx,
          "let idx=1;inNext=p[idx]===null;errors=0;"
          "try{let wrong=p[2];}catch{errors++;}"
          "try{p[1]=2;}catch{errors++;}"
          "let array:number[]=[1];try{let wrong=array[1];}catch{errors++;}"
          "p.push(2);answer=p[0]+p[1];"),0);
      check_equal(toad_script_get_num(ctx,"inNext"),1.0);
      check_equal(toad_script_get_num(ctx,"errors"),3.0);
      check_equal(toad_script_get_num(ctx,"answer"),42.0);
    }

    it("preflights optional positions before a typed rest and protects the required prefix") {
      check_equal(toad_script_run(ctx,
          "let p:[id:int64,label?:string,...values:number[]]=[40];errors=0;"
          "try{p.push('x',2,'bad');}catch{errors++;}size=p.length;"
          "try{p.push(1);}catch{errors++;}p.push('ok',2);"
          "answer=p[0]+p.pop();label=p.pop();absent=p[1]===null;"
          "try{p.pop();}catch{errors++;}"
          "let q:[number?,string?]=[];q.push(42,'text');"
          "try{q.push(5);}catch{errors++;}removed=q.pop();last=q.pop();"),0);
      check_equal(toad_script_get_num(ctx,"size"),1.0);
      check_equal(toad_script_get_num(ctx,"errors"),4.0);
      check_equal(toad_script_get_num(ctx,"answer"),42.0);
      check_equal(toad_script_get_str(ctx,"label"),"ok");
      check_equal(toad_script_get_num(ctx,"absent"),1.0);
      check_equal(toad_script_get_str(ctx,"removed"),"text");
      check_equal(toad_script_get_num(ctx,"last"),42.0);
    }

    it("checks optional tuple ordering, missing arguments and dynamic item types") {
      const char *invalid[] = {
          "let x:[number?,string]=[1,'s'];",
          "let x:[a?:number,b:string]=[1,'s'];",
          "let x:[number,...xs?:number[]]=[1];",
          "let x:[...string[]?]=[];",
          "let x:[number,string?]=[];",
          "let x:[number,string?]=[42,2];",
          "let x:[number,string?]=[42,null];",
          "let x:[number,string?]=[42];let s:string=x[1];",
          "let x:[number,string?]=[42];let y:[number,string]=x;",
          "let x:readonly [number,number?]=[40];x.push(2);",
          "function sum(x:number,y:number){return x+y;}let p:[number,number?]=[1];sum(...p);"
      };
      for (size_t i=0;i<sizeof(invalid)/sizeof(invalid[0]);++i)
        check_equal(toad_script_compile_ast(ctx,invalid[i]),-1);
      check_equal(toad_script_run(ctx,
          "function dynamic():any{return [42,false];}let p:[number,string?]=dynamic();"),-1);
      check_contains(toad_script_get_error(ctx),"p[1]");
    }

    it("checks variadic tuples on binding, destructuring, spreading and changes to the tail") {
      check_equal(toad_script_run(ctx,
          "type Packet<T>=[tag:string,...values:T[]];let p:Packet<int64>=['ok'];"
          "errors=0;try{p.pop();}catch{errors++;}p.push(40,2);"
          "try{p.push(3,'x');}catch{errors++;}"
          "let [label,...ns]:Packet<int64>=p;let last:Packet<int64>[2]=ns[1];"
          "function read(x:string,...args:int64[]):int64{return args[0]+args[1];}"
          "let copy:Parameters<typeof read>=[...p];answer=read(...copy);"
          "function choose<T>(xs:[string,...T[]]):T{return xs[1];}"
          "let chosen:number=choose(['more',42]);exact=is_int64(last);"), 0);
      check_equal(toad_script_get_num(ctx, "errors"), 2.0);
      check_equal(toad_script_get_num(ctx, "answer"), 42.0);
      check_equal(toad_script_get_num(ctx, "chosen"), 42.0);
      check_equal(toad_script_get_num(ctx, "exact"), 1.0);
      check_equal(toad_script_get_str(ctx, "label"), "ok");
      check_equal(toad_script_run(ctx,
          "try{p[2]='wrong';}catch{errors++;}after=p.pop()+p.pop();size=p.length;"), 0);
      check_equal(toad_script_get_num(ctx, "errors"), 3.0);
      check_equal(toad_script_get_num(ctx, "after"), 42.0);
      check_equal(toad_script_get_num(ctx, "size"), 1.0);
      check_equal(toad_script_run(ctx,
          "function dynamic():any{return ['ok',2,'bad'];}let data:[string,...number[]]=dynamic();"), -1);
      check_contains(toad_script_get_error(ctx), "data[2]");
    }

    it("rejects invalid intersections, utility arguments and tuple shapes before execution") {
      const char *bad[] = {
          "let x:{a:number}&{b:number}={a:1};",
          "let x:{a?:number}&{a:2}={};",
          "let x:{a:number}&{readonly a:number}={a:42};x.a=1;",
          "let x:{n:{a:number}}&{n:{b:number}}={n:{a:2}};",
          "let x:number&string=42;",
          "let x:NonNullable<string|null>=null;",
          "let x:Exclude<1|2,2>=2;",
          "let x:Extract<string|number,string>=42;",
          "let x:Awaited<Promise<number>>='bad';",
          "type A=Parameters<number>;",
          "type A=ReturnType<string>;",
          "type A=NonNullable<string,number>;",
          "type A=Extract<number>;",
          "function id<T extends number>(v:T):T{return v;}let v:ReturnType<typeof id>='bad';",
          "let a:[string,...number[]]=[];",
          "let a:[string,...number[]]=['x',true];",
          "let a:[string,...number]=['x',1];",
          "let a:readonly [string,...number[]]=['x'];a.push(42);",
          "let a:[string,...number[]]=['x',42];a[1]='bad';",
          "type F=(x:number,...y:string)=>number;",
          "let f:(x:number,y?:number)=>number=(x:number,y:number)=>x+y;",
      };
      for (size_t i = 0; i < sizeof(bad) / sizeof(*bad); ++i) {
        check_equal(toad_script_compile_ast(ctx, bad[i]), -1);
        check_contains(toad_script_get_error(ctx), "Type error");
      }
      check_equal(toad_script_compile_ast(ctx, "type A=[...number[],string];"), -1);
      check_equal(toad_script_compile_ast(ctx, "type F=(x?:number,y:string)=>number;"), -1);
      check_equal(toad_script_compile_ast(ctx,
          "type A=1|2|3|4;type B=A|A;type C=B|B;type D=C|C;type F=D|D;type G=F|F;"
          "type H=G|G;type Product=H&H;"), -1);
      check_contains(toad_script_get_error(ctx), "Type expansion limit exceeded");
    }

    it("projects fields with mapped utility types while preserving readonly and optional flags") {
      check_equal(toad_script_run(ctx,
          "interface User{readonly id:number;name:string;bonus?:number;}"
          "type Patch<T>=Partial<T>;type Keys<T,K extends keyof T>=Pick<T,K>;"
          "type Named=Omit<User,'bonus'>;let named:Named={id:40,name:'Ada'};"
          "let id:Keys<User,'id'>=named;let patch:Patch<User>={bonus:2};"
          "let updated:Required<User>={...named,bonus:patch.bonus??0};"
          "let profile:Pick<User,'name'|'bonus'>={name:updated.name};"
          "result=id.id+updated.bonus;label=profile.name;"),0);
      check_equal(toad_script_get_num(ctx,"result"),42.0);
      check_equal(toad_script_get_str(ctx,"label"),"Ada");
      check_equal(toad_script_run(ctx,
          "errors=0;try{id.id=1;}catch{errors++;}try{patch.id=1;}catch{errors++;}"
          "try{updated.delete('bonus');}catch{errors++;}"
          "try{profile.bonus='bad';}catch{errors++;}removed=patch.delete('bonus');"),0);
      check_equal(toad_script_get_num(ctx,"errors"),4.0);
      check_equal(toad_script_get_num(ctx,"removed"),1.0);
    }

    it("resolves keyof, typeof and indexed access types without evaluating the source") {
      check_equal(toad_script_run(ctx,
          "const cfg={host:'local',port:40} as const;type Config=typeof cfg;"
          "let host:Config['host']='local';let port:keyof Config='port';"
          "enum Status{Wait=1,Done=2}type Names=keyof typeof Status;"
          "let key:Names='Done';let mixed:Config[keyof Config]=40;"
          "type Row=[string,number];let count:Row[1]=2;let item:Row[number]='name';"
          "let values:Config['port'][]=[40];let value:typeof values[number]=40;"
          "result=cfg[port]+Status[key];label=host;"
          "if(typeof mixed==='int64'){sum=mixed+count;}"),0);
      check_equal(toad_script_get_num(ctx,"result"),42.0);
      check_equal(toad_script_get_num(ctx,"sum"),42.0);
      check_equal(toad_script_get_str(ctx,"label"),"local");
    }

    it("bounds expanded alias trees before copying and remains usable after rejection") {
      check_equal(toad_script_compile_ast(ctx,
          "type Pair<T>={left:T;right:T};"
          "type Quad<T>=Pair<Pair<T>>;type Wide<T>=Quad<Quad<T>>;"
          "function use(x:Wide<Wide<Wide<Wide<number>>>>):number{return 1;}"),-1);
      check_not_null(strstr(toad_script_get_error(ctx),"Type expansion limit"));
      check_equal(toad_script_run(ctx,
          "function valid(x:string|number):number{if(typeof x==='number'){return 1;}"
          "if(typeof x==='int64'){return x;}return x.length;}result=valid(42);"),0);
      check_equal(toad_script_get_num(ctx,"result"),42.0);
    }

    it("checks finite keys and open string records in persistent bindings and returned closures") {
      check_equal(toad_script_run(ctx,
          "type Dict<T>=Record<string,T>;type Keys='base'|'fee';"
          "let prices:Record<Keys,number>={base:40,fee:2};"
          "let totals:Dict<number>={};let key='sum';totals[key]=prices.base+prices.fee;"
          "let groups:Dict<int64[]>={a:[1,2]};"
          "function make(){return (s:Dict<number>):number=>s.sum??0;}read=make();"
          "let frozen:Readonly<Dict<number>>={n:0};"),0);
      check_equal(toad_script_run(ctx,
          "errors=0;try{totals[key]='bad';}catch{errors++;}"
          "try{totals={sum:0,x:false};}catch{errors++;}"
          "try{totals.extra='bad';}catch{errors++;}"
          "try{prices.delete('base');}catch{errors++;}"
          "try{frozen.missing=1;}catch{errors++;}"
          "try{read({bad:'x'});}catch{errors++;}"
          "try{groups['a'][1]='bad';}catch{errors++;}"
          "result=read(totals);removed=totals.delete(key);after=read(totals);"
          "integer=groups.a[0]===1;"),0);
      check_equal(toad_script_get_num(ctx,"errors"),7.0);
      check_equal(toad_script_get_num(ctx,"result"),42.0);
      check_equal(toad_script_get_num(ctx,"removed"),1.0);
      check_equal(toad_script_get_num(ctx,"after"),0.0);
      check_equal(toad_script_get_num(ctx,"integer"),1.0);
    }

    it("rejects invalid utility types, keys, indexed reads and known record writes at compile time") {
      const char *invalid[]={
        "type Bad=Pick<{x:number},'y'>;",
        "type Bad=Required<number>;",
        "type Bad=Record<number,string>;",
        "type Bad=Partial<{x:number},{b:string}>;",
        "type Bad=Record<'ok'|'x\\0y',number>;",
        "type Bad=typeof missing;",
        "type Bad=[string,number][2];",
        "type Bad={x:number}['missing'];",
        "type Bad=keyof string;",
        "type Row={x?:number};let item:Required<Row>={};",
        "type R={readonly id:number};let item:Partial<R>={};item.id=1;",
        "let row:Record<'x'|'y',number>={x:1};",
        "let d:Record<string,number>={key:false};",
        "let d:Record<string,number>={};let k='x';d[k]='x';",
        "let d:Record<string,number>={};d.missing=false;",
        "let cfg={x:42};let k:keyof typeof cfg='no';",
        "enum Kind{One=1}let k:keyof typeof Kind='1';",
        "type Row={x?:number};let n:Row['x']='bad';",
        "type Row={id:number;name:string};let x:Row[keyof Row]=40;let sum=x+2;",
        "function f(x:string|number){if(typeof x==='number'){return 0;}return x.length;}"
      };
      for(size_t i=0;i<sizeof(invalid)/sizeof(invalid[0]);++i) {
        int rc=toad_script_compile_ast(ctx,invalid[i]);
        if(rc==0) fprintf(stderr,"Unexpectedly accepted %s\n",invalid[i]);
        check_equal(rc,-1);
      }
    }

    it("keeps a repeated typed pipeline bounded across caught failures and class replacement") {
      const char *source =
          "enum Run{Low=1,High=2}"
          "interface Cell<T>{readonly value:T;}"
          "class Price implements Cell<number>{constructor(private cents:number){}"
          "get value():number{return this.cents;}}"
          "let row:Record<'base'|'fee',number>={base:40,fee:2};"
          "let values=Array.from(Object.values(row),n=>new Price(n).value);"
          "let sorted=values.toSorted((a,b)=>a-b);"
          "function* stream(){yield* sorted;}"
          "let dict:Record<string,number>={};"
          "for(const [i,n] of Array.from(stream()).entries()){dict['k'+i]=n;}"
          "function input():any{return 'bad';}"
          "try{dict.k0=input();}catch{errors++;}"
          "answer=(dict.k0??0)+(dict.k1??0);mode=Run.High;";
      toad_script_bind_num(ctx,"errors",0);
      toad_script_compiled_t *plan=toad_script_compile(ctx,source);
      check_not_null(plan);
      toad_script_memory_stats_t warm,end;
      for (int i=0; i<16; ++i) check_equal(toad_script_exec(ctx,plan),0);
      check_equal(toad_script_get_memory_stats(ctx,&warm),0);
      for (int i=0; i<4096; ++i) {
        check_equal(toad_script_exec(ctx,plan),0);
        check_equal(toad_script_get_num(ctx,"answer"),42.0);
      }
      check_equal(toad_script_get_memory_stats(ctx,&end),0);
      toad_script_compiled_free(plan);
      if (end.context_bytes!=warm.context_bytes)
        fprintf(stderr,"Pipeline retained %zu -> %zu bytes\n",warm.context_bytes,end.context_bytes);
      check_equal(end.context_bytes,warm.context_bytes);
      check_equal(toad_script_get_num(ctx,"errors"),4112.0);
      check_equal(toad_script_get_num(ctx,"mode"),2.0);
      check_equal(toad_script_run(ctx,"after=Array.from(stream()).join('/');"),0);
      check_equal(toad_script_get_str(ctx,"after"),"2/40");
    }

    it("resolves forward signatures against their declaring scope and diagnoses type cycles") {
      check_equal(toad_script_run(ctx,
          "let target:number=40;"
          "function nested(){let target:string='ok';return read(2);}"
          "function run(){let target:string='ok';return new Row<string>(42,target).n;}"
          "function read(n:typeof target):number{return n+target;}"
          "class Row<T>{constructor(public n:typeof target,public id:T){}}"
          "answer=nested();rowValue=run();"
          "function odd(n:number):boolean{return n>0&&even(n-1);}"
          "function even(n:number):boolean{return n===0||odd(n-1);}"
          "parity=odd(3)?1:0;"), 0);
      check_equal(toad_script_get_num(ctx, "answer"), 42.0);
      check_equal(toad_script_get_num(ctx, "rowValue"), 42.0);
      check_equal(toad_script_get_num(ctx, "parity"), 1.0);
      check_equal(toad_script_compile_ast(ctx, "function foo(x:typeof foo){return 0;}"), -1);
      check_contains(toad_script_get_error(ctx), "No known binding type");
      check_equal(toad_script_compile_ast(ctx,
          "function a(x:typeof b){return 0;}function b(x:typeof a){return 0;}"), -1);
      check_contains(toad_script_get_error(ctx), "No known binding type");
    }

    it("resolves alias arguments in the caller and free names in the declaration") {
      check_equal(toad_script_run(ctx,
          "type T=number;let n:number|string='before';n=42;"
          "type Pair<Q>={value:T;tag:Q};interface Box<Q>{value:typeof n;tag:Q}"
          "type Both<T>=Pair<T>&Box<T>;n='later';"
          "function read(){type T=string;let n:string='local';"
          "let a:Pair<T>={value:40,tag:n};let b:Box<T>={value:2,tag:n};"
          "let c:Both<T>={value:a.value+b.value,tag:b.tag};return c.value;}"
          "answer=read();"), 0);
      check_equal(toad_script_get_num(ctx, "answer"), 42.0);
      check_equal(toad_script_compile_ast(ctx,
          "type T=number;type R={v:T};function f(){type T=string;let x:R={v:'bad'};}"), -1);
      check_contains(toad_script_get_error(ctx), "number");
    }

    it("distributes conditional aliases only for a bare parameter and narrows the selected branch") {
      check_equal(toad_script_run(ctx,
          "type Value<T>=T extends {value:any}?T['value']:T extends any[]?T[number]:never;"
          "type Input={value:number}|{error:string}|null;let a:Value<Input>=40;"
          "let b:Value<number[]|null>=2;answer=a+b;"
          "type Whole<T>=[T] extends [number]?'num':'other';"
          "let whole:Whole<string|number>='other';"
          "type Name<T>=T extends number?T extends 42?'answer':'num':'other';"
          "let tag:Name<42|boolean>='answer';"
          "type Filter<T,U>=T extends U?T:never;let choice:Filter<1|2|3,2|3>=2;"
          "type Group=1|2;let joint:Group extends 1?'one':'both'='both';"
          "let broad:string|number extends number?'one':'both'='both';"
          "let loose:Name<any>='other';let opaque:Name<unknown>='other';"
          "function input():any{return 'bad';}errors=0;"
          "try{let bad:Value<Input>=input();}catch{errors++;}"), 0);
      check_equal(toad_script_get_num(ctx, "answer"), 42.0);
      check_equal(toad_script_get_num(ctx, "errors"), 1.0);
      const char *bad[] = {
          "type A<T>=T extends number?number:string;let x:A<42>='bad';",
          "type A<T>=[T] extends [number]?1:2;let x:A<number|string>=1;",
          "type A<T>=T extends never?1:2;let x:A<never>=1;",
          "type A<T>=T extends number?Missing:string;",
          "type A<T>=T extends number?A<T>:string;",
          "type A<T>=T extends number?1:2;function f<T>(n:T):A<T>{return 1;}",
      };
      for (size_t i = 0; i < sizeof(bad) / sizeof(*bad); ++i) {
        check_equal(toad_script_compile_ast(ctx, bad[i]), -1);
        check_contains(toad_script_get_error(ctx), "Type error");
      }
      check_equal(toad_script_compile_ast(ctx, "type A<T>=T extends number?1;"), -1);
      check_contains(toad_script_get_error(ctx), "conditional type");
    }

    it("maps finite keys with distinct value types and preserves declaration modifiers") {
      check_equal(toad_script_run(ctx,
          "type Quote={readonly base:number;fee?:number};"
          "type Copy<T>={[K in keyof T]:T[K]};"
          "type Edit<T>={-readonly [K in keyof T]-?:T[K]};"
          "type Patch<T>={+readonly [K in keyof T]+?:T[K]};"
          "let quote:Copy<Quote>={base:40};let edit:Edit<Quote>={base:quote.base,fee:2};"
          "let patch:Patch<Quote>={fee:2};edit.base+=edit.fee;answer=edit.base;"
          "type Tag<T>={[P in keyof T]:{key:P;value:T[P]}};"
          "let item:Tag<{n:number}>={n:{key:'n',value:42}};tagged=item.n.value;"
          "type Types<K>={[P in K]:P extends 'key'?string:number};"
          "let row:Types<'key'|'value'>={key:'ok',value:42};projected=row.value;"
          "let empty:Copy<{}>={};"), 0);
      check_equal(toad_script_get_num(ctx, "answer"), 42.0);
      check_equal(toad_script_get_num(ctx, "tagged"), 42.0);
      check_equal(toad_script_get_num(ctx, "projected"), 42.0);
      check_equal(toad_script_run(ctx,
          "errors=0;try{quote.base=0;}catch{errors++;}try{patch.fee=0;}catch{errors++;}"
          "try{item.n.key='other';}catch{errors++;}try{edit.fee=null;}catch{errors++;}"
          "try{row.value='bad';}catch{errors++;}again=quote.base+patch.fee;"), 0);
      check_equal(toad_script_get_num(ctx, "errors"), 5.0);
      check_equal(toad_script_get_num(ctx, "again"), 42.0);
    }

    it("selects common keys and projects indexes across union variants and open dictionaries") {
      check_equal(toad_script_run(ctx,
          "type Row={a:string;n:number;tag:'a'}|{b:boolean;n:string;tag:'b'};"
          "let k:keyof Row='tag';let t:Row['tag']='b';let n:Row['n']=42;"
          "type Args=Parameters<(n:number,x?:string)=>number>;let base:Args[0]=40;"
          "let label:Args[number]='ok';let dict:{[name:string]:number;}={base:base};"
          "type Fees<T>={[K in string]:T};let fees:Fees<number>={};fees.extra=2;"
          "answer=(dict.base??0)+(fees.extra??0);"
          "let locked:{readonly [name:string]:number}={n:42};"
          "type Data=Record<string,number>|{id:string};let name:keyof Data='id';"
          "let id:Data['id']='ok';"), 0);
      check_equal(toad_script_get_num(ctx, "answer"), 42.0);
      check_equal(toad_script_run(ctx,
          "errors=0;try{fees.extra='bad';}catch{errors++;}try{locked.n=0;}catch{errors++;}"
          "try{dict.base=null;}catch{errors++;}again=dict.base+fees.extra;"), 0);
      check_equal(toad_script_get_num(ctx, "errors"), 3.0);
      check_equal(toad_script_get_num(ctx, "again"), 42.0);
    }

    it("specializes record and callable utilities without retaining the alias scope") {
      check_equal(toad_script_run(ctx,
          "type Patch<T>=Partial<T>;"
          "function patch<T>(v:Patch<T>):Patch<T>{return v;}"
          "function full<T>(v:T):Required<T>{return v;}"
          "function pick<T,K extends keyof T>(v:T,k:K):Pick<T,K>{return v;}"
          "function omit<T,K extends keyof T>(v:T,k:K):Omit<T,K>{return v;}"
          "function row<K extends string,V>(v:Record<K,V>):Record<K,V>{return v;}"
          "function pair<T>(v:T&{extra:number}):T&{extra:number}{return v;}"
          "function call<T>(x:ReturnType<T>,args:Parameters<T>):ReturnType<T>{return x;}"), 0);
      check_equal(toad_script_run_jit(ctx,
          "let p=patch<{base:number}>({});let a=full<{n?:number}>({n:40});"
          "let b=pick({n:2,label:'ok'},'n');let c=omit({n:40,label:'ok'},'label');"
          "let d=row<'fee',number>({fee:2});let both=pair<{base:number}>({base:40,extra:2});"
          "answer=(p.base??0)+a.n+b.n;second=c.n+d.fee;third=both.base+both.extra;"
          "let n:number=call<(v:string)=>number>(42,['ok']);fourth=n;"), 0);
      check_equal(toad_script_get_num(ctx, "answer"), 42.0);
      check_equal(toad_script_get_num(ctx, "second"), 42.0);
      check_equal(toad_script_get_num(ctx, "third"), 42.0);
      check_equal(toad_script_get_num(ctx, "fourth"), 42.0);
      check_equal(toad_script_compile_ast(ctx, "patch<{n:number}>({n:'bad'});"), -1);
      check_contains(toad_script_get_error(ctx), "number");
      check_equal(toad_script_compile_ast(ctx, "let x=pick({n:42},'n');let y=x.label;"), -1);
      check_contains(toad_script_get_error(ctx), "label");
      check_equal(toad_script_compile_ast(ctx, "call<(v:string)=>number>(42,[true]);"), -1);
      check_equal(toad_script_compile_ast(ctx, "pair<{base:number}>({base:42});"), -1);
    }

    it("selects open conditional types per member and evaluates only matching projections") {
      check_equal(toad_script_run_jit(ctx,
          "function read<T>(v:T):T extends {value:number}?T['value']:never{return v.value;}"
          "function tag<T>(v:T):T extends string?1:2{if(typeof v=='string')return 1;return 2;}"
          "function whole<T>(v:T,x:any):[T] extends [number]?'n':'both'{return x;}"
          "function choose<T>(v:T):T extends number?number:string{return v;}"
          "function relay<U>(v:U):U extends number?number:string{return choose<U>(v);}"
          "function take<T>(v:T):NonNullable<T>{if(v==null)throw 'null';return v;}"
          "function keep<T>(v:T):Extract<T,number>{return v;}"
          "function skip<T>(v:T):Exclude<T,string>{return v;}"
          "let first:number=read<{value:number}|{error:string}>({value:40});"
          "let numeric:2=tag(42);let text:1=tag('ok');let label:'both'=whole<number|string>(42,'both');"
          "let n:number=relay(42);let s:string=relay('ok');"
          "let a:number=take<number|null>(40);let b:number=keep<number|string>(2);"
          "let c:number=skip<number|string>(42);"
          "answer=first+numeric;second=a+b;third=c;fourth=n;words=label+s;"
          "errors=0;try{choose(true);}catch(e){errors++;}"
          "try{keep<number|string>('bad');}catch(e){errors++;}"), 0);
      check_equal(toad_script_get_num(ctx, "answer"), 42.0);
      check_equal(toad_script_get_num(ctx, "second"), 42.0);
      check_equal(toad_script_get_num(ctx, "third"), 42.0);
      check_equal(toad_script_get_num(ctx, "fourth"), 42.0);
      check_equal(toad_script_get_str(ctx, "words"), "bothok");
      check_equal(toad_script_get_num(ctx, "errors"), 2.0);
    }

    it("keeps inferred names local while specializing templates, tuples, functions and records") {
      check_equal(toad_script_run(ctx,
          "function unbox<T>(v:T):T extends {amount:infer T}?T:never{return v.amount;}"
          "function first<T>(v:T):T extends [infer F,...infer Rest]?F:never{return v[0];}"
          "function run<T>(fn:T):T extends (x:number)=>infer R?R:never{return fn(1);}"
          "function field<T>(v:T):T extends {x:infer A,y:infer A}?A:never{return v.x;}"
          "type Part<S>=S extends `id:${infer N extends number}`?N:never;"
          "function parse<T>(v:T,x:any):Part<T>{return x;}"
          "let a:number=unbox({amount:40});let b:number=first([2,'end']);"
          "let c:number=run((x:number):number=>x+41);let d:42=parse('id:42',42);"
          "let multi:string|number=field({x:42,y:'ok'});"
          "answer=a+b;second=c;third=d;fourth=multi;"
          "errors=0;try{parse('id:42',43);}catch(e){errors++;}"), 0);
      check_equal(toad_script_get_num(ctx, "answer"), 42.0);
      check_equal(toad_script_get_num(ctx, "second"), 42.0);
      check_equal(toad_script_get_num(ctx, "third"), 42.0);
      check_equal(toad_script_get_num(ctx, "fourth"), 42.0);
      check_equal(toad_script_get_num(ctx, "errors"), 1.0);
    }

    it("preserves mapped modifiers, filtered keys and nested values through generic calls") {
      check_equal(toad_script_run(ctx,
          "function clone<T>(v:T):{[K in keyof T]:T[K]}{return v;}"
          "function edit<T>(v:T):{-readonly [K in keyof T]-?:T[K]}{return v;}"
          "function project<T,K extends keyof T>(v:T,k:K):{[P in K]:T[P]}{return v;}"
          "function deep<T>(v:T):{[K in keyof T]:{[P in keyof T[K]]:T[K][P]}}{return v;}"
          "type Summary<T>={[K in keyof T as K extends 'skip'?never:`read${Capitalize<K>}`]:"
          "    T[K] extends {v:infer V}?V:never};"
          "function transform<T>(v:T,x:any):Summary<T>{return x;}"
          "let a=clone<{n?:number}>({});let b=edit<{readonly n?:number}>({n:40});b.n+=2;"
          "let c=project({amount:42,fee:2},'amount');let d=deep({amount:{n:42}});"
          "let z=transform({skip:false,n:{v:1}},{readN:42});let n:number=z.readN;"
          "answer=(a.n??0)+b.n;second=c.amount;third=d.amount.n;fourth=n;errors=0;"
          "try{transform({skip:false,n:{v:1}},{readN:'bad'});}catch{errors++;}"
          "try{edit<{n?:number}>({});}catch{errors++;}"), 0);
      check_equal(toad_script_get_num(ctx, "answer"), 42.0);
      check_equal(toad_script_get_num(ctx, "second"), 42.0);
      check_equal(toad_script_get_num(ctx, "third"), 42.0);
      check_equal(toad_script_get_num(ctx, "fourth"), 42.0);
      check_equal(toad_script_get_num(ctx, "errors"), 2.0);
      check_equal(toad_script_compile_ast(ctx, "let v=clone<{readonly n:number}>({n:42});v.n=0;"), -1);
      check_contains(toad_script_get_error(ctx), "readonly");
      check_equal(toad_script_compile_ast(ctx, "let v=project({n:42,x:1},'n');let y=v.x;"), -1);
      check_contains(toad_script_get_error(ctx), "Property 'x'");
    }

    it("compares deferred signature operands with local key and capture names by position") {
      check_equal(toad_script_run(ctx,
          "interface I{clone<T>(v:T):{[K in keyof T]:T[K]};"
          " amount<T>(v:T):T extends {x:infer V}?V:never;}"
          "let obj:I={clone<U>(v:U):{[P in keyof U]:U[P]}{return v;},"
          " amount<A>(v:A):A extends {x:infer B}?B:never{return v.x;}};"
          "let left:number=obj.clone({n:40}).n;let right:number=obj.amount({x:2});"
          "answer=left+right;"), 0);
      check_equal(toad_script_get_num(ctx, "answer"), 42.0);
      const char *bad[] = {
          "interface I{f<T>(v:T):Pick<T,'a'>;}let x:I={f<T>(v:T):Pick<T,'b'>{return v;}};",
          "interface I{f<T>(v:T):{[K in keyof T]:number};}"
          "let x:I={f<U>(v:U):{[K in keyof U]:string}{return v;}};",
          "interface I{f<T>(v:T):T extends number?number:string;}"
          "let x:I={f<U>(v:U):U extends number?string:number{return v;}};",
          "function f<T>(v:T):T extends number?number:string{return true;}",
          "function f<T>(v:T):T extends number?number:string{return v;}let n:number=f('bad');",
          "function f<T>(v:T):T extends number?number:Missing{return v;}",
          "function f<T>(v:T):T extends {x:infer V}?V:V{return v;}",
          "function f<T>(v:T):{[K in keyof T]:Missing}{return v;}",
          "function f<T>(v:T):T extends string?T['bad']:number{return v;}f('word');",
          "function f<T>(v:T):Partial<T>{return v;}f(1);",
          "function f<T>(v:T):ReturnType<T>{return v;}f(1);",
      };
      for (size_t i = 0; i < sizeof(bad) / sizeof(*bad); ++i) {
        int rc = toad_script_compile_ast(ctx, bad[i]);
        if (!rc) fprintf(stderr, "Accepted invalid deferred type in %s\n", bad[i]);
        check_equal(rc, -1);
        check_contains(toad_script_get_error(ctx), "Type error");
      }
    }

    it("infers the remainder of nullable parameters before narrowing generic predicates") {
      check_equal(toad_script_run(ctx,
          "function has<T>(x:T|null):x is T{return x!=null;}"
          "function read(x:number|null):number{if(has(x))return x;return 2;}"
          "function force<T>(x:T|null):T{return x!;}"
          "function unwrap(x:number|string|null){let v:number|string=force(x);return v;}"
          "function orElse<T>(x:T|null,y:T):T{return x??y;}"
          "let n:number=orElse(null,42);answer=read(40)+read(null);"
          "other=unwrap(42);third=n;empty=has(null)?0:1;"), 0);
      check_equal(toad_script_get_num(ctx, "answer"), 42.0);
      check_equal(toad_script_get_num(ctx, "other"), 42.0);
      check_equal(toad_script_get_num(ctx, "third"), 42.0);
      check_equal(toad_script_get_num(ctx, "empty"), 1.0);
    }

    it("keeps specialized closures and generator contracts live across later programs") {
      check_equal(toad_script_run(ctx,
          "function make<T>(x:T){return (v:any):T extends number?number:string=>v;}"
          "function patch<T>(x:any){let v:Partial<T>=x;return (x:any)=>{v.n=x;return v;};}"
          "function* one<T>(x:T):Generator<T extends string?string:number>{yield x;}"
          "class Box<A>{constructor(public x:A){}"
          " copy():{[P in keyof A]:A[P]}{return this.x;}"
          " choose<T>(v:T):T extends number?A:string{return this.x;}}"
          "numberOnly=make(0);textOnly=make('word');update=patch<{n:number}>({});"
          "it=one(42);box=new Box({n:42});"), 0);
      check_equal(toad_script_run(ctx,
          "answer=numberOnly(42);label=textOnly('ok');next=update(42).n;"
          "second=it.next().value;third=box.copy().n;fourth=box.choose(1).n;"
          "errors=0;try{numberOnly('bad');}catch{errors++;}try{textOnly(0);}catch{errors++;}"
          "try{update('bad');}catch{errors++;}"), 0);
      check_equal(toad_script_get_num(ctx, "answer"), 42.0);
      check_equal(toad_script_get_num(ctx, "next"), 42.0);
      check_equal(toad_script_get_num(ctx, "second"), 42.0);
      check_equal(toad_script_get_num(ctx, "third"), 42.0);
      check_equal(toad_script_get_num(ctx, "fourth"), 42.0);
      check_equal(toad_script_get_str(ctx, "label"), "ok");
      check_equal(toad_script_get_num(ctx, "errors"), 3.0);
      check_equal(toad_script_compile_ast(ctx,
          "let n:number=numberOnly(42);let s:string=textOnly('ok');"
          "let v=box.copy();total=v.n+n;"), 0);
      toad_script_memory_stats_t warm, end;
      for (int i = 0; i < 16; ++i) check_equal(toad_script_exec_ast(ctx), 0);
      check_equal(toad_script_get_memory_stats(ctx, &warm), 0);
      for (int i = 0; i < 1024; ++i) check_equal(toad_script_exec_ast(ctx), 0);
      check_equal(toad_script_get_memory_stats(ctx, &end), 0);
      check_equal(end.context_bytes, warm.context_bytes);
      check_equal(toad_script_get_num(ctx, "total"), 84.0);
    }

    it("keeps closed projections and compound specializations equivalent at the return boundary") {
      check_equal(toad_script_run(ctx,
          "function read<T,K extends keyof T>(v:T,k:K):T[K]{return v[k];}"
          "function hold<T,K extends keyof T>(v:T,k:K){"
          "let selected:T[K]=v[k];return (x:any)=>{selected=x;return selected;};}"
          "function exact<T>(v:T,x:any):T extends number?T:string{return x;}"
          "function mixed<T>(v:T,x:any):T extends number?number:string{return x;}"
          "function locked<T>(v:T,x:any){let saved:T extends number?T:Readonly<T>=x;"
          "return (n:any)=>{saved.n=n;return saved;};}"
          "let n:number=read({n:40,label:'other'},'n');"
          "let tuple:[number,string]=[2,'x'];let b:number=read(tuple,0);"
          "let missing:number|null=read<{n?:number},'n'>({},'n');"
          "let key:'n'|'s'='n';let selected:number|string=read<{n:number,s:string},'n'|'s'>({n:42,s:'s'},key);"
          "let a=exact<42>(42,42);let c=mixed<number|string>('s',42);"
          "write=hold({x:{n:40},y:1},'x');change=locked({n:1},{n:42});"
          "answer=n+b+(missing??0);value=selected;first=a;second=c;errors=0;"
          "try{exact<42>(42,41);}catch{errors++;}"), 0);
      check_equal(toad_script_run(ctx,
          "third=write({n:42}).n;try{write({n:'bad'});}catch{errors++;}"
          "try{change(3);}catch{errors++;}"), 0);
      check_equal(toad_script_get_num(ctx, "answer"), 42.0);
      check_equal(toad_script_get_num(ctx, "value"), 42.0);
      check_equal(toad_script_get_num(ctx, "first"), 42.0);
      check_equal(toad_script_get_num(ctx, "second"), 42.0);
      check_equal(toad_script_get_num(ctx, "third"), 42.0);
      check_equal(toad_script_get_num(ctx, "errors"), 3.0);
    }

    it("resolves chained loop labels in blocks and switches in repeated execution plans") {
      check_equal(toad_script_compile_ast(ctx,
          "count=0;innerCount=0;outer:for(let i=0;i<5;i++){"
          "a:b:for(let j=0;j<4;j++){innerCount++;if(j==0)continue a;"
          "switch(i){case 0:continue outer;case 1:count+=40;break b;default:break outer;}}"
          "count+=2;}stop:switch(1){case 1:while(true){break stop;}count+=100;}"), 0);
      for (int n = 0; n < 8; ++n) {
        check_equal(toad_script_exec_ast(ctx), 0);
        check_equal(toad_script_get_num(ctx, "count"), 42.0);
        check_equal(toad_script_get_num(ctx, "innerCount"), 6.0);
      }
      check_equal(toad_script_run_jit(ctx,
          "i=0;seen=0;outer:do{i++;while(true){try{continue outer;}finally{seen++;}}"
          "seen+=100;}while(i<3);"), 0);
      check_equal(toad_script_get_num(ctx, "i"), 3.0);
      check_equal(toad_script_get_num(ctx, "seen"), 3.0);
    }

    it("keeps label names local and preserves object syntax and newline termination") {
      check_equal(toad_script_run(ctx,
          "let pair=()=>{outer:40,inner:2};let other=()=>{'value':42};"
          "let item=pair();answer=item.outer+item.inner;quoted=other().value;"
          "n=0;outer:for(let i=0;i<3;i++){function f(){outer:while(true){n++;break outer;}}"
          "f();continue outer;}outer:while(true){let outer=0;n++;break\nouter;}"), 0);
      check_equal(toad_script_get_num(ctx, "answer"), 42.0);
      check_equal(toad_script_get_num(ctx, "quoted"), 42.0);
      check_equal(toad_script_get_num(ctx, "n"), 4.0);
      check_equal(toad_script_compile_ast(ctx, "a:while(true){a:for(;;){break a;}}"), -1);
      check_contains(toad_script_get_error(ctx), "unique active label");
      check_equal(toad_script_compile_ast(ctx, "x:x:do{break;}while(false);"), -1);
      check_contains(toad_script_get_error(ctx), "unique active label");
      check_equal(toad_script_compile_ast(ctx, "s:t:switch(1){case 1:continue s;}"), -1);
      check_contains(toad_script_get_error(ctx), "loop label for continue");
      check_equal(toad_script_compile_ast(ctx, "while(true){break missing;}"), -1);
      check_contains(toad_script_get_error(ctx), "enclosing loop or switch label");
      check_equal(toad_script_compile_ast(ctx, "x:while(true){function f(){break x;}break;}"), -1);
      check_contains(toad_script_get_error(ctx), "enclosing loop or switch label");
      check_equal(toad_script_compile_ast(ctx, "x:while(true){let f=()=>{continue x;};break;}"), -1);
      check_contains(toad_script_get_error(ctx), "enclosing loop or switch label");
    }

    it("closes abandoned iterators once and lets finally supersede a pending jump") {
      check_equal(toad_script_run(ctx,
          "closed=0;function* src(){try{yield 1;yield 2;}finally{closed++;}}"
          "hits=0;outer:for(let i=0;i<4;i++){for(let a of src()){"
          "try{if(i===2)break outer;continue outer;}finally{hits++;}}hits+=100;}"
          "function f(){outer:while(true){for(let x of [1,2]){"
          "try{continue outer;}finally{return 42;}}}return 0;}answer=f();"
          "i=0;loop:for(;i<3;i++){for(let j=0;j<3;j++){try{break loop;}finally{continue loop;}}}"
          "function* bad(){try{yield 1;}finally{throw 'close';}}"
          "why='';try{stop:for(let i=0;i<3;i++){for(let n of bad()){break stop;}}}catch(e){why=e;}"), 0);
      check_equal(toad_script_get_num(ctx, "closed"), 3.0);
      check_equal(toad_script_get_num(ctx, "hits"), 3.0);
      check_equal(toad_script_get_num(ctx, "answer"), 42.0);
      check_equal(toad_script_get_num(ctx, "i"), 3.0);
      check_equal(toad_script_get_str(ctx, "why"), "close");
    }

    it("resumes labelled jumps through suspended finally blocks and generator switches") {
      check_equal(toad_script_run(ctx,
          "function* g(){outer:for(let i=0;i<4;i++){for(let j=0;j<2;j++){"
          "try{yield i;if(i==2)break outer;continue outer;}finally{yield i+10;}}yield 90;}"
          "return 42;}it=g();a=it.next().value;b=it.next().value;"), 0);
      check_equal(toad_script_run(ctx,
          "c=it.next().value;d=it.next().value;fifth=it.next().value;f=it.next().value;"), 0);
      check_equal(toad_script_run(ctx,
          "end=it.next().value;"
          "function* values(){outer:for(let i=0;i<3;i++){switch(i){"
          "case 0:yield 40;continue outer;case 1:yield 2;break outer;}yield 7;}return 42;}"
          "let v=values();sum=v.next().value+v.next().value;last=v.next().value;"), 0);
      check_equal(toad_script_get_num(ctx, "a"), 0.0);
      check_equal(toad_script_get_num(ctx, "b"), 10.0);
      check_equal(toad_script_get_num(ctx, "c"), 1.0);
      check_equal(toad_script_get_num(ctx, "d"), 11.0);
      check_equal(toad_script_get_num(ctx, "fifth"), 2.0);
      check_equal(toad_script_get_num(ctx, "f"), 12.0);
      check_equal(toad_script_get_num(ctx, "end"), 42.0);
      check_equal(toad_script_get_num(ctx, "sum"), 42.0);
      check_equal(toad_script_get_num(ctx, "last"), 42.0);
    }

    it("tracks the current generic receiver of a dynamic assignment until replacement") {
      check_equal(toad_script_run(ctx,
          "class Box<A>{constructor(public x:A){}"
          " choose<T>(v:T):T extends number?A:string{return this.x;}}"
          "box=new Box({n:42});answer=box.choose(1).n;other=box.choose<number>(1).n;box='ok';"
          "obj={id<T>(x:T):T{return x;}};third=obj.id(42);obj=null;"
          "fn=<T>(x:T):T=>x;fourth=fn(42);fn=(v)=>v;label=fn('text');"), 0);
      check_equal(toad_script_get_num(ctx, "answer"), 42.0);
      check_equal(toad_script_get_num(ctx, "other"), 42.0);
      check_equal(toad_script_get_num(ctx, "third"), 42.0);
      check_equal(toad_script_get_num(ctx, "fourth"), 42.0);
      check_equal(toad_script_get_str(ctx, "box"), "ok");
      check_equal(toad_script_get_str(ctx, "label"), "text");
    }

    it("checks explicit array element types and keeps generic callbacks separate") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_BARE);
      check_not_null(ctx);
      int rc = toad_script_run_jit(ctx,
          "function id<T>(x:T):T{return x;}"
          "function twice<T>(v:T):T[]{return [v,v];}"
          "function copy<T>(xs:T[]):T[]{return Array.from<T,T>(xs,id);}"
          "let a:number[]=Array.of<number>(...list(20,1));"
          "let b:number[]=a.map<number>(id);"
          "let c:number[]=copy(b.flatMap<number>(twice));"
          "sum=c.reduce<number>((s,n)=>s+n,0);"
          "let word:string=c.reduceRight<string>((s,n)=>s+'x','');count=word.length;"
          "function* inputs():Generator<number>{yield 40;yield 2;}"
          "total=Array.from<number>(inputs()).reduce<number>((a,b)=>a+b,0);"
          "text=Array.from<number,string>([40,2],x=>'a').join('');"
          "empty=Array.of<string>().length;");
      if (rc) fprintf(stderr, "Generic arrays: %s\n", toad_script_get_error(ctx));
      check_equal(rc, 0);
      check_equal(toad_script_get_num(ctx, "sum"), 42.0);
      check_equal(toad_script_get_num(ctx, "count"), 4.0);
      check_equal(toad_script_get_num(ctx, "total"), 42.0);
      check_equal(toad_script_get_str(ctx, "text"), "aa");
      check_equal(toad_script_get_num(ctx, "empty"), 0.0);
      toad_script_free(ctx);
    }

    it("preserves exact literal types in packed input and respects namespace shadowing") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_BARE);
      check_not_null(ctx);
      int rc = toad_script_run(ctx,
          "let a=Array.of<42>(...[42]);let b=Array.from<int64>([40,2]);"
          "let n:42=a[0];exact=n;let i:int64=b[0];total=i+b[1];"
          "try{let v:any=[42.5];Array.from<int64>(v);}catch(err){bad=err;}"
          "{class Array{static of<T>(v:T):T{return v;}}let v:number=Array.of<number>(42);shadow=v;}"
          "{class Object{static keys<T>(v:T):T{return v;}}other=Object.keys<number>(42);}");
      if (rc) fprintf(stderr, "Array inputs and lexical names: %s\n", toad_script_get_error(ctx));
      check_equal(rc, 0);
      check_equal(toad_script_get_num(ctx, "exact"), 42.0);
      check_equal(toad_script_get_num(ctx, "total"), 42.0);
      check_equal(toad_script_get_num(ctx, "shadow"), 42.0);
      check_equal(toad_script_get_num(ctx, "other"), 42.0);
      check_contains(toad_script_get_str(ctx, "bad"), "int64");
      toad_script_free(ctx);
    }

    it("stops array callbacks at the first dynamic type mismatch and closes iterators") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_BARE);
      check_not_null(ctx);
      int rc = toad_script_run(ctx,
          "let calls=0;let closed=0;let wrong:any=x=>{calls++;return 'bad';};"
          "let values:any=[1,'bad'];function* items(){try{yield 1;yield 'bad';yield 3;}finally{closed++;}}"
          "try{Array.of<number>(...values);}catch(err){ofError=err;}"
          "try{[1,2].map<number>(wrong);}catch(err){mapError=err;}"
          "try{[1,2].flatMap<number>(wrong);}catch(err){flatError=err;}"
          "try{[1,2].reduce<number>(wrong,0);}catch(err){reduceError=err;}"
          "try{Array.from<number,number>(items(),n=>{calls++;return n;});}catch(err){inputError=err;}"
          "try{Array.from<number,number>(items(),wrong);}catch(err){outputError=err;}"
          "let seed:any='bad';try{[1,2].reduce<number>(wrong,seed);}catch(err){seedError=err;}");
      if (rc) fprintf(stderr, "Array callback checks: %s\n", toad_script_get_error(ctx));
      check_equal(rc, 0);
      check_equal(toad_script_get_num(ctx, "calls"), 5.0);
      check_equal(toad_script_get_num(ctx, "closed"), 2.0);
      const char *names[] = {"ofError", "mapError", "flatError", "reduceError",
                             "inputError", "outputError", "seedError", NULL};
      for (const char **p = names; *p; ++p)
        check_contains(toad_script_get_str(ctx, *p), "expects 'number'");
      toad_script_free(ctx);
    }

    it("rejects invalid array result types, seeds and generic arities before execution") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_BARE);
      check_not_null(ctx);
      const char *invalid[] = {
        "Array.of<number>('bad');", "Array.of<number,string>();",
        "Array.from<number>(['bad']);", "Array.from<string,number>([42],x=>1);",
        "Array.from<number,string>([42],x=>x);", "Array.from<number,string>([42]);",
        "Array.isArray<number>([1]);", "[1].map<number>(v=>'bad');",
        "[1].map<number,string>(v=>'bad');", "[1].flatMap<number>(v=>['bad']);",
        "[1].reduce<number>((a,b)=>a,'bad');", "[1].reduce<number>((a,b)=>'bad',0);",
        "[1].reduceRight<string>((a,b)=>a);", "[1].slice<number>(0);",
        "let raw=Array.of<number>();raw.push('bad');",
        "let bad:string[]=Array.from<number>([1]);"
      };
      for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
        int rc = toad_script_compile_ast(ctx, invalid[i]);
        if (rc == 0) fprintf(stderr, "Unexpectedly accepted %s\n", invalid[i]);
        check_equal(rc, -1);
      }
      toad_script_free(ctx);
    }

    it("specializes generic sequence callbacks from the element type and declared arity") {
      check_equal(toad_script_run_jit(ctx,
          "function has<T>(x:T|null):x is T{return x!=null;}"
          "function clean<T>(v:(T|null)[]):T[]{return v.filter(has);}"
          "function id<T>(v:T):T{return v;}"
          "function read<T>(x:T):T extends {value:infer V}?V:never{return x.value;}"
          "function cmp<T>(a:T,b:T):T extends number?number:never{return a-b;}"
          "function plus<T extends number>(a:T,b:T):number{return a+b;}"
          "let xs:(number|null)[]=[40,null,2];let ys:number[]=clean<number>(xs);"
          "let v:number|null=xs.find(has);let w:number|null=xs.findLast(has);"
          "let zs:number[]=xs.filter(<U>(x:U|null):x is U=>x!=null);"
          "let rows=[{value:40},{value:2}];let vals:number[]=Array.from(rows,read);"
          "let fresh:number[]=rows.map(read);let copy:number[]=vals.map(id);"
          "let sorted=sort(ys,cmp);let reversed=zs.toSorted(cmp);"
          "answer=copy[0]+fresh[1];second=(v??0)+(w??0);third=sorted[0]+reversed[1];"
          "fourth=ys.reduce(plus,0);"), 0);
      check_equal(toad_script_get_num(ctx, "answer"), 42.0);
      check_equal(toad_script_get_num(ctx, "second"), 42.0);
      check_equal(toad_script_get_num(ctx, "third"), 42.0);
      check_equal(toad_script_get_num(ctx, "fourth"), 42.0);
      check_equal(toad_script_compile_ast(ctx,
          "function id<T>(v:T):T{return v;}let src:number[]=[1];let bad:string[]=src.map(id);"), -1);
      check_contains(toad_script_get_error(ctx), "number[]");
      check_equal(toad_script_compile_ast(ctx,
          "function f<T extends string>(v:T):T{return v;}let src:number[]=[1];src.map(f);"), -1);
      check_contains(toad_script_get_error(ctx), "constraint");
    }

    it("uses separate callback bindings on each call and validates dynamic generic results") {
      check_equal(toad_script_run(ctx,
          "class Box<X>{constructor(public value:X){}"
          " project<T>(v:T):T extends number?X:string{return this.value;}}"
          "function id<T>(v:T):T{return v;}"
          "function bad<T>(x:T):T extends number?number:string{let value:any='bad';return value;}"
          "let box=new Box(42);let xs:number[]=[40,2];let labels:string[]=['a','b'];"
          "let ys:number[]=xs.map(box.project);let copy:number[]=xs.map(id);"
          "let words:string[]=Array.from(labels,id);let empty:number[]=[];"
          "answer=ys[0];sum=copy[0]+copy[1];text=words.join('');size=empty.map(id).length;"
          "errors=0;try{xs.map(bad);}catch{errors++;}try{Array.from(xs,bad);}catch{errors++;}"), 0);
      check_equal(toad_script_get_num(ctx, "answer"), 42.0);
      check_equal(toad_script_get_num(ctx, "sum"), 42.0);
      check_equal(toad_script_get_str(ctx, "text"), "ab");
      check_equal(toad_script_get_num(ctx, "size"), 0.0);
      check_equal(toad_script_get_num(ctx, "errors"), 2.0);
    }

    it("recovers retained callback signatures and annotated sequence types across programs") {
      check_equal(toad_script_run(ctx,
          "function has<T>(v:T|null):v is T{return v!=null;}"
          "function project<T>(x:T):T extends {n:infer N}?N:never{return x.n;}"
          "function cmp<T>(a:T,b:T):T extends number?number:never{return a-b;}"
          "let inputs:(number|null)[]=[40,null,2];let rows:{n:number}[]=[{n:40},{n:2}];"
          "let original:number[]=[40,2];"), 0);
      check_equal(toad_script_run(ctx,
          "let a=inputs.filter(has);let b=Array.from(rows,project);let c=sort(original,cmp);"
          "answer=a[0]+a[1];second=b[0]+b[1];third=c[0]+c[1];"), 0);
      check_equal(toad_script_get_num(ctx, "answer"), 42.0);
      check_equal(toad_script_get_num(ctx, "second"), 42.0);
      check_equal(toad_script_get_num(ctx, "third"), 42.0);
      check_equal(toad_script_compile_ast(ctx,
          "let src:(number|null)[]=[1,null];let bad:string[]=src.filter(has);"), -1);
      check_contains(toad_script_get_error(ctx), "number[]");
    }

    it("follows recursive record and interface edges through branches and mutual references") {
      check_equal(toad_script_run(ctx,
          "interface Link {value:number; next?:Link}"
          "function sum(node:Link):number{"
          "  if(!node.next)return node.value;"
          "  return node.value+sum(node.next);"
          "}"
          "interface A {n:number;b?:B}interface B {n:number;a?:A}"
          "let pair:A={n:40,b:{n:2}};"
          "answer=sum({value:pair.n,next:{value:pair.b!.n}});"
          "type Chain={v:number,next:Chain|null};"
          "function take(node:Chain):number{if(node.next){let n=node.next.v;node.next=null;return n;}return 0;}"
          "second=take({v:0,next:{v:42,next:null}});"), 0);
      check_equal(toad_script_get_num(ctx, "answer"), 42.0);
      check_equal(toad_script_get_num(ctx, "second"), 42.0);
    }

    it("infers recursive generic arguments and projects the element type through nested indexes") {
      toad_script_compiled_t *plan = toad_script_compile(ctx,
          "type Tree<A=number>={v:A,children:Tree<A>[]};"
          "type Item<T>=Tree<T>['children'][number];"
          "function head<T>(x:Item<T>):T{return x.v;}"
          "function call<A>(x:Tree<A>):A{return head<A>(x.children[0]);}"
          "let root:Tree={v:40,children:[{v:2,children:[]}]};"
          "let key:keyof Item<number>='v';"
          "let n:Tree<number>['children'][number]['v']=call(root);"
          "answer=root[key]+n;"
          "label=call<string>({v:'a',children:[{v:'b',children:[]}]});");
      check_not_null(plan);
      for (int i = 0; i < 2; ++i) {
        check_equal(toad_script_exec(ctx, plan), 0);
        check_equal(toad_script_get_num(ctx, "answer"), 42.0);
        check_equal(toad_script_get_str(ctx, "label"), "b");
      }
      toad_script_compiled_free(plan);
    }

    it("accepts recursive tuples, dictionaries, unions and structurally equivalent named records") {
      check_equal(toad_script_run(ctx,
          "type Pair=[number,Pair?];let p:Pair=[40,[2]];"
          "type Directory=Record<string,Directory>;let tree:Directory={left:{},right:{}};"
          "type Json=number|string|boolean|null|Json[]|{[k:string]:Json};"
          "let payload:Json={items:[false,{n:42},null]};"
          "type A={next?:A,v:number};type B={next?:B,v:number};"
          "function convert(x:A):B{return x;}"
          "answer=convert({v:p[0]+p[1]![0]}).v;"), 0);
      check_equal(toad_script_get_num(ctx, "answer"), 42.0);
    }

    it("reports recursive mismatch paths and leaves the previous value intact on failed writes") {
      check_equal(toad_script_run(ctx,
          "type Node={v:number,next?:Node};"
          "function from(x:any):Node{return x;}"
          "let x:Node={v:1,next:{v:41}};function set(a:any){x.next=a;}"
          "try{from({v:1,next:{v:'bad'}});}catch(e){first=e;}"
          "try{set({v:'bad'});}catch(e){second=e;}"
          "answer=x.v+x.next!.v;"), 0);
      check_contains(toad_script_get_str(ctx, "first"), "Return value.next.v expects 'number'");
      check_contains(toad_script_get_str(ctx, "second"), "next.v expects 'number'");
      check_equal(toad_script_get_num(ctx, "answer"), 42.0);
    }

    it("bounds checks on cyclic object graphs and recovers on the next call") {
      check_equal(toad_script_run(ctx,
          "class Link{constructor(public v:number,public next:any){}}"
          "type Chain={v:number,next:Chain|null};function from(x:any):Chain{return x;}"
          "let node:any=new Link(42,null);node.next=node;"
          "try{from(node);}catch(e){failure=e;}"
          "node.next=null;answer=from(node).v;"), 0);
      check_contains(toad_script_get_str(ctx, "failure"), "Type check limit exceeded");
      check_equal(toad_script_get_num(ctx, "answer"), 42.0);
    }

    it("statically rejects unguarded recursion, changing arguments and inconsistent recursive fields") {
      const char *invalid[] = {
        "type A=A|null;",
        "type A=B;type B=A;",
        "type A={self:A|null}['self'];",
        "type A=Partial<A>;",
        "interface A extends B{}interface B extends A{}",
        "type A<T>={v:T,next?:A<T[]>};",
        "type A={next?:A,v:number};type B={next?:B,v:string};function f(x:A):B{return x;}",
        "interface A{v:number;next?:A}let x:A={v:1,next:{v:'bad'}};",
        "type A={v:number,children:A[]};function f(a:A):string{return a.children[0].v;}",
        "type A={v:number,children:A[]};function f(a:A){a.children[0].v='wrong';}",
        "type A={v:number,children:A[]};function f(a:A){a.children.push({v:'wrong',children:[]});}",
        "type A={v:number,next:A|null};function f(a:A){if(a.next){a.next=null;return a.next.v;}}"
      };
      for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
        int rc = toad_script_compile_ast(ctx, invalid[i]);
        if (rc == 0) fprintf(stderr, "Unexpectedly accepted %s\n", invalid[i]);
        check_equal(rc, -1);
      }
    }

    it("checks declared host constants in the executing context without replacing them") {
      toad_script_compiled_t *plan = toad_script_compile(ctx,
          "let total:number=prices.reduce<number>((s,v)=>s+v,0);"
          "answer=total+fee;label=title;"
          "declare const prices:Prices, fee:number, title:string;"
          "type Prices=number[];");
      check_not_null(plan);
      if (!plan) return;
      check_equal(toad_script_exec(ctx, plan), -1);
      check_contains(toad_script_get_error(ctx), "Undefined variable 'prices'");
      double values[] = {19, 21};
      check_equal(toad_script_bind_vec(ctx, "prices", values, 2), 0);
      toad_script_bind_str(ctx, "fee", "bad");
      toad_script_bind_str(ctx, "title", "base");
      check_equal(toad_script_exec(ctx, plan), -1);
      check_contains(toad_script_get_error(ctx), "fee expects 'number'");
      toad_script_bind_num(ctx, "fee", 2);
      check_equal(toad_script_exec(ctx, plan), 0);
      check_equal(toad_script_get_num(ctx, "answer"), 42.0);
      check_equal(toad_script_get_str(ctx, "label"), "base");
      toad_script_ctx_t *other = toad_script_init(TOAD_SCRIPT_INIT_BARE);
      check_not_null(other);
      check_equal(toad_script_bind_vec(other, "prices", values, 1), 0);
      toad_script_bind_str(other, "title", "second");
      toad_script_bind_num(other, "fee", 1);
      check_equal(toad_script_exec(other, plan), 0);
      check_equal(toad_script_get_num(other, "answer"), 20.0);
      check_equal(toad_script_get_str(other, "label"), "second");
      toad_script_compiled_free(plan);
      toad_script_free(other);
      check_equal(toad_script_run(ctx, "fee=4;title='changed';"), 0);
      check_equal(toad_script_get_num(ctx, "fee"), 4.0);
      check_equal(toad_script_get_str(ctx, "title"), "changed");
    }

    it("preserves declared value types in closures and respects lexical shadowing") {
      check_equal(toad_script_run(ctx, "let input={n:40,next:{n:2}};"), 0);
      toad_script_compiled_t *plan = toad_script_compile(ctx,
          "interface Row{n:number;next?:Row}declare const input:Row;"
          "function read():number{let row:typeof input=input;"
          "return row.next?row.n+row.next.n:row.n;}"
          "function local(input:string){return input;}"
          "answer=read();text=local('ok');"
          "{let input='inner';shadow=input;}");
      check_not_null(plan);
      if (!plan) return;
      check_equal(toad_script_exec(ctx, plan), 0);
      toad_script_compiled_free(plan);
      check_equal(toad_script_get_num(ctx, "answer"), 42.0);
      check_equal(toad_script_get_str(ctx, "text"), "ok");
      check_equal(toad_script_get_str(ctx, "shadow"), "inner");
      check_equal(toad_script_run(ctx, "input={n:8};again=read();"), 0);
      check_equal(toad_script_get_num(ctx, "again"), 8.0);
      check_equal(toad_script_run(ctx, "input={n:40,next:{n:'wrong'}};read();"), -1);
      check_contains(toad_script_get_error(ctx), "input.next.n expects 'number'");
    }

    it("keeps external constants read-only without freezing other scripts or copies") {
      check_equal(toad_script_run(ctx, "let rows=[40,2];let config={n:40,extra:2};"), 0);
      int rc = toad_script_run_jit(ctx,
          "declare const rows:number[];declare const config:{n:number;extra?:number};"
          "let blocked=0;"
          "try{rows[0]=0;}catch(e){blocked++;}"
          "try{rows.push(1);}catch(e){blocked++;}"
          "try{rows.pop();}catch(e){blocked++;}"
          "try{config.n=0;}catch(e){blocked++;fieldError=e;}"
          "try{config.delete('extra');}catch(e){blocked++;}"
          "let copy=rows;copy[0]=99;copied=copy[0];"
          "a=rows[0]+rows[1];b=config.n+(config.extra??0);");
      if (rc) fprintf(stderr, "Host constants: %s\n", toad_script_get_error(ctx));
      check_equal(rc, 0);
      check_equal(toad_script_get_num(ctx,"blocked"), 5.0);
      check_contains(toad_script_get_str(ctx,"fieldError"), "constant 'config'");
      check_equal(toad_script_get_num(ctx,"a"), 42.0);
      check_equal(toad_script_get_num(ctx,"b"), 42.0);
      check_equal(toad_script_get_num(ctx,"copied"), 99.0);
      check_equal(toad_script_run(ctx, "rows[1]=1;config.n=41;answer=rows[1]+config.n;"), 0);
      check_equal(toad_script_get_num(ctx,"answer"), 42.0);
    }

    it("checks declared input types on resume and rejects a constant edit before yielding") {
      check_equal(toad_script_run(ctx, "let source=[40,2];"), 0);
      check_equal(toad_script_run(ctx,
          "declare const source:number[];"
          "function* count(){yield source[0];yield source[1];}"
          "function* change(){source[0]=yield 0;}"
          "let iter=count();first=iter.next().value;"
          "try{change().next();}catch(e){locked=e;}"), 0);
      check_equal(toad_script_get_num(ctx, "first"), 40.0);
      check_contains(toad_script_get_str(ctx,"locked"), "constant");
      check_equal(toad_script_run(ctx, "source=[40,'wrong'];iter.next();"), -1);
      check_contains(toad_script_get_error(ctx), "source[1] expects 'number'");
    }

    it("checks callable constants and leaves unused data declarations erased") {
      declared_reply_t reply = {.answer = toad_val_num(42)};
      toad_script_bind_func(ctx, "external", declared_reply, &reply);
      check_equal(toad_script_run(ctx,
          "declare const unused:number;declare const external:(v:number)=>number;"
          "let input:any='bad';try{external(input);}catch(e){bad=e;}"
          "answer=external(42);"), 0);
      check_equal(reply.calls, 1);
      check_contains(toad_script_get_str(ctx,"bad"), "number");
      check_equal(toad_script_get_num(ctx,"answer"), 42.0);
      check_equal(toad_script_run(ctx, "value=unused;"), -1);
      check_contains(toad_script_get_error(ctx), "Undefined variable 'unused'");
    }

    it("rejects malformed host constants and writes to a declared binding") {
      const char *invalid[] = {
        "declare const host;",
        "declare const host:UnknownInput;",
        "declare const host:number=2;",
        "declare const host:number, fee;",
        "declare const host:number, fee:number=1;",
        "declare const host:number, host:string;",
        "declare const host:number,;",
        "declare const host:number;let host=1;",
        "declare const host:string;declare const host:string;",
        "declare const host:string;declare function host():string;",
        "declare const host:number;let result:string=host;",
        "declare const host:number;host=1;",
        "declare const host:number;host++;",
        "declare const host:number;[host]=[42];",
        "declare const host:number;for(host of [1,2]){}",
        "declare const host:number;host();"
      };
      for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
        int rc = toad_script_compile_ast(ctx, invalid[i]);
        if (!rc) fprintf(stderr, "Unexpectedly accepted %s\n", invalid[i]);
        check_equal(rc, -1);
      }
    }

    it("binds an ambient function to the executing context and checks dynamic inputs before the call") {
      toad_script_compiled_t *plan = toad_script_compile(ctx,
          "answer=external(value);declare function external(x:number):number;");
      check_not_null(plan);
      toad_script_bind_num(ctx, "value", 21);
      check_equal(toad_script_exec(ctx, plan), -1);
      check_contains(toad_script_get_error(ctx), "Undefined function 'external'");
      declared_reply_t first = {.answer = toad_val_num(42)};
      toad_script_bind_func(ctx, "external", declared_reply, &first);
      check_equal(toad_script_exec(ctx, plan), 0);
      check_equal(toad_script_get_num(ctx, "answer"), 42.0);
      check_equal(first.calls, 1);
      check_equal(first.count, (size_t)1);
      toad_script_bind_str(ctx, "value", "bad");
      check_equal(toad_script_exec(ctx, plan), -1);
      check_contains(toad_script_get_error(ctx), "number");
      check_equal(first.calls, 1);
      toad_script_ctx_t *other = toad_script_init(TOAD_SCRIPT_INIT_BARE);
      check_not_null(other);
      declared_reply_t second = {.answer = toad_val_num(40)};
      toad_script_bind_func(other, "external", declared_reply, &second);
      toad_script_bind_num(other, "value", 1);
      check_equal(toad_script_exec(other, plan), 0);
      check_equal(toad_script_get_num(other, "answer"), 40.0);
      second.answer = toad_val_str(vstr_from_cstr("bad"));
      check_equal(toad_script_exec(other, plan), -1);
      check_contains(toad_script_get_error(other), "Return value");
      check_equal(second.calls, 2);
      check_equal(first.calls, 1);
      toad_script_compiled_free(plan);
      toad_script_free(other);
    }

    it("specializes declared generics in closures and validates arity after expanding spreads") {
      declared_reply_t reply = {.answer = toad_val_num(42)};
      toad_script_bind_func(ctx, "external", declared_reply, &reply);
      check_equal(toad_script_run_jit(ctx,
          "declare function external<T extends number>(n:T,extra?:number):number;"
          "type Params=Parameters<typeof external>;type Result=ReturnType<typeof external>;"
          "let args:Params=[2,3];let n:Result=external<number>(...args);answer=n;"
          "function dynamic(x:any):any{return x;}errors=0;"
          "try{external<number>(...dynamic([]));}catch{errors++;}"
          "try{external<number>(...dynamic([1,2,3]));}catch{errors++;}"
          "try{external<number>(...dynamic([1,'bad']));}catch{errors++;}"
          "function read(v:number){return external(v);}saved=()=>read(42);"), 0);
      check_equal(toad_script_get_num(ctx, "answer"), 42.0);
      check_equal(toad_script_get_num(ctx, "errors"), 3.0);
      check_equal(reply.calls, 1);
      check_equal(reply.count, (size_t)2);
      check_equal(toad_script_run(ctx, "later=saved();"), 0);
      check_equal(toad_script_get_num(ctx, "later"), 42.0);
      check_equal(reply.calls, 2);
      check_equal(reply.count, (size_t)1);
      check_equal(toad_script_run(ctx,
          "declare function external(...values:number[]):void;"
          "empty=external(1,2,3)===null;"
          "function local(){let external=(v:string)=>v;return external('local');}"
          "message=local();"), 0);
      check_equal(toad_script_get_num(ctx, "empty"), 1.0);
      check_equal(toad_script_get_str(ctx, "message"), "local");
      check_equal(reply.calls, 3);
      check_equal(reply.count, (size_t)3);
    }

    it("validates ambient predicate and assertion claims even for native results") {
      declared_reply_t reply = {.answer = toad_val_bool(1)};
      toad_script_bind_func(ctx, "is_text", declared_reply, &reply);
      toad_script_bind_func(ctx, "expect_text", declared_reply, &reply);
      check_equal(toad_script_run(ctx,
          "declare function is_text(x:unknown):x is string;"
          "declare function expect_text(x:unknown):asserts x is string;"
          "function read(x:unknown):string{expect_text(x);return x;}"
          "function word(x:unknown):string{if(is_text(x))return x;return '';}"
          "result=word('ok')+read('!');"
          "try{is_text(1);}catch(err){first=err;}try{expect_text(null);}catch(err){second=err;}"), 0);
      check_equal(toad_script_get_str(ctx, "result"), "ok!");
      check_contains(toad_script_get_str(ctx, "first"), "predicate disagrees");
      check_contains(toad_script_get_str(ctx, "second"), "Assertion failed");
      check_equal(reply.calls, 4);
    }

    it("rejects invalid ambient signatures and statically inconsistent calls before execution") {
      const char *invalid[] = {
        "declare function f(x:number):number;f('bad');",
        "declare function f(x:number):number;f();",
        "declare function f(x:number):number;f(1,2);",
        "declare function f(x:number):number;let a:string=f(1);",
        "declare function f<T extends number>(x:T):T;f<string>('s');",
        "declare function f(x:number,x:string):number;",
        "declare function f(x?:number,y:string):number;",
        "declare function f(...x:number):number;",
        "declare function f(x:Missing):number;",
        "declare function f(x:number):string{return 'hi';}",
        "declare function f():void;function f(){}",
        "declare function f():void;let f=1;",
        "declare function f():void;f=()=>1;",
        "declare function f():void;let g=f;",
        "if(true)declare function f():void;"
      };
      for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
        int rc = toad_script_compile_ast(ctx, invalid[i]);
        if (rc == 0) fprintf(stderr, "Unexpectedly accepted %s\n", invalid[i]);
        check_equal(rc, -1);
      }
    }

    it("narrows typed and truth assertions across calls, conditional checks and retained signatures") {
      check_equal(toad_script_run(ctx,
          "function need(v:unknown):asserts v is number{if(!is_number(v))throw 'expected number';}"
          "function ensure(ok:unknown):asserts ok{if(!ok)throw 'condition';}"
          "function word(v:unknown):v is string{return typeof v=='string';}"
          "function read(v:unknown):number{need(v);return v;}"
          "function text(v:unknown):string{ensure(typeof v=='string');return v;}"
          "function size(v:unknown):number{ensure(word(v));return v.length;}"
          "function defined(v:number|null):number{ensure(v!==null);return v;}"
          "function present<T>(v:T|null):asserts v is T{if(v===null)throw 'missing';}"
          "function head(v:number|null):number{present(v);return v;}"
          "function test<T>(v:unknown):asserts v is T{}"
          "function typed(v:unknown):number{test<number>(v);return v;}"
          "type Out=ReturnType<typeof need>;function pass():Out{return;}"
          "answer=read(40)+size('hi');label=text('yes');value=head(42);generic=typed(42);"
          "zero=defined(0);empty=pass()===null&&need(1)===null;"), 0);
      check_equal(toad_script_run(ctx,
          "function again(x:unknown):number{need(x);return x;}"
          "later=again(42);errors=0;try{need('x');}catch(err){why=err;}"
          "try{test<string>(1);}catch{errors++;}try{ensure(false);}catch{errors++;}"), 0);
      check_equal(toad_script_get_num(ctx, "answer"), 42.0);
      check_equal(toad_script_get_num(ctx, "value"), 42.0);
      check_equal(toad_script_get_num(ctx, "generic"), 42.0);
      check_equal(toad_script_get_num(ctx, "zero"), 0.0);
      check_equal(toad_script_get_num(ctx, "empty"), 1.0);
      check_equal(toad_script_get_num(ctx, "later"), 42.0);
      check_equal(toad_script_get_num(ctx, "errors"), 2.0);
      check_equal(toad_script_get_str(ctx, "label"), "yes");
      check_equal(toad_script_get_str(ctx, "why"), "expected number");
    }

    it("binds assertion parameters by position in callbacks, object and class methods") {
      check_equal(toad_script_run_jit(ctx,
          "type Check=(subject:unknown)=>asserts subject is string;"
          "const requireWord:Check=(x:unknown):asserts x is string=>{if(typeof x!='string')throw 'word';};"
          "function checked(x:unknown,cb:Check):number{cb(x);return x.length;}"
          "interface Validator{num(tag:string,x:unknown):asserts x is number;}"
          "let check:Validator={num(msg:string,arg:unknown):asserts arg is number{"
          "if(!is_number(arg))throw msg;}};"
          "function read(v:unknown):number{check.num('num',v);return v;}"
          "class Guard{has<T>(v:T|null):asserts v is T{if(v===null)throw 'missing';}}"
          "function first(v:number|null):number{const g=new Guard();g.has(v);return v;}"
          "let required:(v:unknown)=>void=requireWord;required('ok');"
          "answer=read(40)+checked('hi',requireWord);other=first(42);"
          "try{read('wrong');}catch(err){why=err;}"), 0);
      check_equal(toad_script_run(ctx,
          "failed=0;try{checked('hi',(v:unknown):void=>{});}catch{failed++;}"
          "try{checked('hi',(v)=>{});}catch{failed++;}"), 0);
      check_equal(toad_script_get_num(ctx, "answer"), 42.0);
      check_equal(toad_script_get_num(ctx, "other"), 42.0);
      check_equal(toad_script_get_num(ctx, "failed"), 2.0);
      check_equal(toad_script_get_str(ctx, "why"), "num");
    }

    it("checks the original assertion subject at normal exit and preserves thrown errors") {
      check_equal(toad_script_compile_ast(ctx,
          "function lie(x:unknown):asserts x is number{x=42;}"
          "function truth(x:unknown):asserts x{return;}"
          "function own(x:unknown):asserts x is number{throw 'own';}"
          "function field(v:any):asserts v is {n:number}{v.n=42;}"
          "class Box{n:any='';}let box=new Box();field(box);answer=box.n;"
          "function init(v:unknown='ok'):asserts v is string{}init();"
          "errors=0;try{lie('no');}catch(err){why=err;errors++;}"
          "try{truth(0);}catch{errors++;}try{truth('');}catch{errors++;}"
          "try{field({n:'bad'});}catch{errors++;}"
          "try{own(null);}catch(err){original=err;}"), 0);
      for (int i = 0; i < 16; ++i) {
        check_equal(toad_script_exec_ast(ctx), 0);
        check_equal(toad_script_get_num(ctx, "answer"), 42.0);
        check_equal(toad_script_get_num(ctx, "errors"), 4.0);
        check_contains(toad_script_get_str(ctx, "why"), "Assertion failed for parameter 'x'");
        check_equal(toad_script_get_str(ctx, "original"), "own");
      }
    }

    it("rejects incompatible assertion signatures and invalidates proofs when the value changes") {
      const char *invalid[] = {
        "function f(x:unknown):asserts y is string{}",
        "function f(...xs:unknown[]):asserts xs is string[]{}",
        "function f(x:number):asserts x is string{}",
        "function f(x:unknown):asserts x is string{return true;}",
        "async function f(x:unknown):asserts x is string{}",
        "function* f(x:unknown):asserts x is string{yield x;}",
        "let check:(x:unknown)=>asserts x is string=(x:unknown):void=>{};",
        "let check:(x:unknown)=>asserts x is string=(x)=>{};",
        "let check:(x:unknown)=>asserts x is string=(x:unknown):x is string=>true;",
        "function f(x:unknown):asserts x is string{}let g:(v:unknown)=>asserts v=f;",
        "function f(x:unknown,y:unknown):asserts x{}let g:(a:unknown,b:unknown)=>asserts b=f;",
        "function f(x:unknown):asserts x is string{}function g(v:unknown):number{f(v);return v;}",
        "function f(x:unknown):asserts x is string{}function g(v:unknown):string{f?.(v);return v;}",
        "function f(x:unknown):asserts x is string{}function g(v:unknown):string{f(...[v]);return v;}",
        "function f(x:unknown):asserts x is string{}function g(v:unknown):string{f(v);v=0;return v;}",
        "function f(x:unknown,y:unknown):asserts x is string{}"
        "function g(v:unknown):string{f(v,v=1);return v;}",
        "function f(x:unknown):asserts x is string{}"
        "function g(v:string|number):string{try{f(v);}catch{}return v;}",
        "function f(x:unknown):asserts x is string{}"
        "function g(v:string|number,b:boolean):string{if(b)f(v);return v;}",
        "function g(v:unknown):string{if(typeof v==='string'){v=1;return v;}return '';}"
      };
      for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
        int rc = toad_script_compile_ast(ctx, invalid[i]);
        if (rc == 0) fprintf(stderr, "Unexpectedly accepted %s\n", invalid[i]);
        check_equal(rc, -1);
      }
    }

    it("narrows both branches of named predicates including a negated early return") {
      check_equal(toad_script_run(ctx,
          "function word(x:unknown):x is string{return typeof x=='string';}"
          "function size(x:string|number):number{if(!word(x))return x;let text:string=x;return text.length;}"
          "function isCount(x:unknown):x is {count:number}{return typeof x=='map';}"
          "function count(x:unknown):number{if(isCount(x))return x.count;return 0;}"
          "function has<T>(v:T|null):v is T{return v!=null;}"
          "function total(v:number|null):number{if(has<number>(v))return v;return 0;}"
          "let ok:boolean=word('hi');answer=ok?size(40)+size('hi'):0;"
          "picked=count({count:42});known=total(42);"), 0);
      check_equal(toad_script_run(ctx,
          "function retained(x:string|number):number{if(word(x))return x.length;return x;}"
          "later=retained('hi')+retained(40);"), 0);
      check_equal(toad_script_get_num(ctx, "answer"), 42.0);
      check_equal(toad_script_get_num(ctx, "picked"), 42.0);
      check_equal(toad_script_get_num(ctx, "known"), 42.0);
      check_equal(toad_script_get_num(ctx, "later"), 42.0);
    }

    it("selects predicate subjects by parameter position on arrows, callbacks and methods") {
      check_equal(toad_script_run_jit(ctx,
          "type Word=(value:unknown)=>value is string;"
          "const valid:Word=(actual:unknown):actual is string=>typeof actual=='string';"
          "interface Check{word(tag:number,v:unknown):v is string;}"
          "let check:Check={word(t:number,arg:unknown):arg is string{return typeof arg=='string';}};"
          "function asLength(x:string|number):number{if(check.word(1,x))return x.length;return x;}"
          "function use(x:unknown,p:Word):number{if(p(x)){let s:string=x;return s.length;}return 0;}"
          "let xs:(number|string)[]=['a',42,'b'];let words:string[]=xs.filter(valid);"
          "let found:string|null=xs.find(valid);let last:string|null=xs.findLast(valid);"
          "let more:string[]=xs.filter((x:unknown):x is string=>typeof x=='string');"
          "let tests:boolean[]=xs.map(valid);"
          "answer=asLength(36)+use('xy',valid)+words.length+more.length;"
          "label=(found?? '')+(last?? '');"), 0);
      check_equal(toad_script_get_num(ctx, "answer"), 42.0);
      check_equal(toad_script_get_str(ctx, "label"), "ab");
    }

    it("checks predicate truth against the input before local rebinding") {
      check_equal(toad_script_run(ctx,
          "function neverWord(x:unknown):x is string{return false;}"
          "function alwaysWord(x:unknown):x is string{return true;}"
          "function rebind(x:unknown):x is string{x='text';return true;}"
          "errors=0;"
          "try{neverWord('yes');}catch{errors++;}"
          "try{alwaysWord(42);}catch{errors++;}"
          "try{rebind(42);}catch{errors++;}"
          "try{[1,2].filter(alwaysWord);}catch{errors++;}"), 0);
      check_equal(toad_script_get_num(ctx, "errors"), 4.0);
    }

    it("rejects invalid predicates, wrong narrowed reads and incompatible filtered arrays") {
      const char *bad[] = {
          "function f(x:number):x is string{return false;}",
          "function f(x:unknown):x is number{return 1;}",
          "function f(x:unknown):x is Missing{return false;}",
          "function f(x:unknown):x is string{return typeof x=='string';}"
          "function g(x:string|number){if(f(x)){let n:number=x;}}",
          "function f(x:unknown):x is string{return typeof x=='string';}"
          "function g(x:string|number){if(!f(x)){let text:string=x;}}",
          "function f(x:unknown):x is string{return typeof x=='string';}"
          "let xs:(string|number)[]=['s',1];let ys:number[]=xs.filter(f);",
          "type Test=(x:number)=>x is string;",
          "let f:(x:unknown)=>x is number=(v:unknown):boolean=>true;",
          "let f:(x:unknown,y:unknown)=>y is string=(a:unknown,b:unknown):a is string=>true;",
      };
      for (size_t i = 0; i < sizeof(bad) / sizeof(*bad); ++i) {
        check_equal(toad_script_compile_ast(ctx, bad[i]), -1);
        check_contains(toad_script_get_error(ctx), "Type error");
      }
      check_equal(toad_script_compile_ast(ctx, "function f(x:unknown):y is string{return false;}"), -1);
      check_contains(toad_script_get_error(ctx), "named non-rest parameter");
      check_equal(toad_script_compile_ast(ctx, "function f(...xs:any[]):xs is string[]{return true;}"), -1);
      check_contains(toad_script_get_error(ctx), "named non-rest parameter");
    }

    it("specializes dependent keys and indexed results across records, arrays and tuples") {
      check_equal(toad_script_run(ctx,
          "function get<T,K extends keyof T>(o:T,k:K):T[K]{return o[k];}"
          "function forward<A,B extends keyof A>(o:A,k:B):A[B]{return get(o,k);}"
          "function first<T extends any[]>(xs:T):T[0]{return xs[0];}"
          "function values<T,K extends keyof T=keyof T>(o:T,k:K):T[K]{return o[k];}"
          "function change<T extends number[]>(x:T){x[0]=42;return x;}"
          "function set<T,K extends keyof T>(o:T,k:K,value:T[K]):T[K]{o[k]=value;return o[k];}"
          "let record={amount:42,name:'ok'};let n:number=forward(record,'amount');"
          "let text:string=get(record,'name');let d:number=values<{v:number}>({v:42},'v');"
          "let data:[number,string]=[42,'hi'];let a:number=get(data,0);let b:string=get(data,1);"
          "let row:{note?:string}={};let v:string|null=get(row,'note');"
          "let key:'amount'|'name'='amount';let both:number|string=get(record,key);"
          "let z:number=get<{x:number},'x'>({x:42},'x');let h:number=first([42]);"
          "let c:number=set({v:0},'v',42);let r:number=change([1])[0];"
          "answer=(text=='ok'&&b=='hi'&&v==null)?n+d+a+z+h+c+r:0;"), 0);
      check_equal(toad_script_get_num(ctx, "answer"), 294.0);
    }

    it("preserves dependent projections in class methods, closures and suspended generators") {
      check_equal(toad_script_run(ctx,
          "class Fields<T>{constructor(public data:T){}"
          "  get<K extends keyof T>(key:K):T[K]{return this.data[key];}}"
          "function reader<T,K extends keyof T>(o:T,k:K):()=>T[K]{return ():T[K]=>o[k];}"
          "function* stream<T,K extends keyof T>(o:T,k:K):Generator<T[K],T[K],T[K]>{"
          "  let v:T[K]=yield o[k];return v;}"
          "let r=reader({v:42},'v');let s=reader({v:'ok'},'v');"
          "let box=new Fields({amount:42,name:'ok'});"
          "let x=stream({v:42},'v');let y=stream({v:'ok'},'v');"
          "first=x.next().value;second=y.next().value;"), 0);
      check_equal(toad_script_run(ctx,
          "let n:number=r();let t:string=s();let amount:number=box.get('amount');"
          "let name:string=box.get('name');last=x.next(42).value;let finish=y.next('ok').value;"
          "answer=(t=='ok'&&name=='ok'&&second=='ok'&&finish=='ok')?amount+n+first+last:0;"), 0);
      check_equal(toad_script_get_num(ctx, "answer"), 168.0);
    }

    it("infers object keys from event names and binds template results per call") {
      check_equal(toad_script_run_jit(ctx,
          "function emit<S extends string>(s:S):`on${S}`{return `on${s}`;}"
          "function cap<S extends string>(s:S,v:Capitalize<S>):Capitalize<S>{return v;}"
          "function changed<T,K extends keyof T>(x:T,event:`${K}Changed`,v:T[K]):T[K]{"
          "  let next:T[K]=v;return next;}"
          "let row={count:1,label:'s'};let a:'onOpen'=emit('Open');let b:'onClose'=emit('Close');"
          "let c:'Count'=cap('count','Count');let n:number=changed(row,'countChanged',42);"
          "let t:string=changed(row,'labelChanged','ok');answer=t=='ok'?n:0;"), 0);
      check_equal(toad_script_get_num(ctx, "answer"), 42.0);
    }

    it("checks dynamic generic arguments, local writes and wrong returns on each invocation") {
      check_equal(toad_script_run(ctx,
          "function get<T,K extends keyof T>(o:T,k:K):T[K]{return o[k];}"
          "function pick<T,K extends keyof T>(o:T,k:K,v:T[K]):T[K]{return v;}"
          "function wrong<T,K extends keyof T>(o:T,k:K,v:any):T[K]{return v;}"
          "function edit<T,K extends keyof T>(o:T,k:K,bad:any){"
          "  let next:T[K]=o[k];next=bad;return next;}"
          "function dynamic(v:any):any{return v;}errors=0;"), 0);
      check_equal(toad_script_run(ctx,
          "try{get({x:1},dynamic('missing'));}catch{errors++;}"
          "try{pick({x:1},'x',dynamic('bad'));}catch{errors++;}"
          "try{wrong({x:1},'x','bad');}catch{errors++;}"
          "try{edit({x:1},'x','bad');}catch{errors++;}"
          "answer=pick({name:'ok',amount:1},'amount',42);"), 0);
      check_equal(toad_script_get_num(ctx, "errors"), 4.0);
      check_equal(toad_script_get_num(ctx, "answer"), 42.0);
    }

    it("rejects invalid key constraints, projections and template-inferred values before execution") {
      const char *bad[] = {
          "function read<T,K>(x:T,k:K):T[K]{return x[k];}",
          "function read<T,K extends keyof T>(x:T,k:K):T[K]{return x[k];}read({n:42},'z');",
          "function read<T,K extends keyof T>(x:T,k:K):T[K]{return x[k];}let s:string=read({n:42},'n');",
          "function read<T,K extends keyof T>(x:T,k:K):T[K]{return x[k];}"
          "let xs:[number,string]=[42,'a'];let n:number=read(xs,1);",
          "function read<T,K extends keyof T>(x:T,k:K):T[K]{return x[k];}"
          "let xs:[number,string]=[42,'a'];read(xs,2);",
          "function set<T,K extends keyof T>(x:T,k:K,v:T[K]):T[K]{return v;}set({n:42},'n','s');",
          "function change<T extends number[]>(x:T){x[0]='s';return x;}",
          "function wrong<T extends {a:number;b:string}>(x:T):T['a']{return x['b'];}",
          "function event<T,K extends keyof T>(x:T,s:`${K}Changed`,v:T[K]):T[K]{return v;}"
          "event({n:1,s:'ok'},'nChanged','bad');",
          "function event<T,K extends keyof T>(x:T,s:`${K}Changed`):string{return s;}"
          "event({n:1},'xChanged');",
          "function cap<S extends string>(s:S,v:Capitalize<S>):Capitalize<S>{return v;}cap('open','Next');",
      };
      for (size_t i = 0; i < sizeof(bad) / sizeof(*bad); ++i) {
        check_equal(toad_script_compile_ast(ctx, bad[i]), -1);
        check_contains(toad_script_get_error(ctx), "Type error");
      }
    }

    it("expands template products and remaps keys with UTF-8 case intrinsics") {
      check_equal(toad_script_run(ctx,
          "type Gets<T>={[K in keyof T as `get${Capitalize<K>}`]:T[K]};"
          "let row:Gets<{amount:number;name:string}>={getAmount:42,getName:'ok'};"
          "type Channel=`${'in'|'out'}-${1|2}-${boolean}`;"
          "let a:Channel='in-1-true';let b:Channel='out-2-false';"
          "let fixed:`${-9223372036854775808}:${true}:${null}`='-9223372036854775808:true:null';"
          "let accent:Uppercase<'\\u00e9lan'|'abc'>='\\u00c9LAN';"
          "let first:Uncapitalize<'\\u00c9LAN'>='\\u00e9LAN';let empty:Lowercase<''>='';"
          "let lower:Lowercase<'Key'>='key';let dollar:`$`='$';"
          "answer=row.getAmount;"), 0);
      check_equal(toad_script_get_num(ctx, "answer"), 42.0);
    }

    it("preserves template type boundaries through lookahead and expression inference") {
      check_equal(toad_script_run_jit(ctx,
          "function identity<T>(value:T):T{return value;}"
          "function label(n:number):`v${number}`{return `v${n}`;}"
          "let typed=(k:`a)${'v'}>`):`a)${'v'}>`=>k;"
          "let s:`ab`=identity<`a${`${'b'}`}`>(`a${'b'}`);"
          "let nested:`a${`b${string}c`}d${number}`='abXcd42';"
          "let empty:``=``;let left:`ab`=`${'a'}${'b'}`;"
          "answer=(label(42)=='v42'&&typed('a)v>')=='a)v>'&&s==left)?42:0;"), 0);
      check_equal(toad_script_get_num(ctx, "answer"), 42.0);
    }

    it("captures UTF-8 characters and constrained primitives from template types") {
      check_equal(toad_script_run(ctx,
          "type EventName<S>=S extends `on${infer N}`?Uncapitalize<N>:never;"
          "let name:EventName<'missing'|'onOpen'|'onClose'>='open';"
          "type Tail<S>=S extends `${infer H}${infer T}`?T:never;"
          "let rest:Tail<'\\u00e9ok'>='ok';"
          "type Pair<S>=S extends `k:${infer K}:${infer V}`?[K,V]:never;"
          "let pair:Pair<'k:x:a:b'>=['x','a:b'];"
          "type Id<S>=S extends `id:${infer N extends number}`?N:never;"
          "type Flag<S>=S extends `flag:${infer B extends boolean}`?B:never;"
          "let id:Id<'id:42'>=42;let fraction:Id<'id:4.25'>=4.25;"
          "let flag:Flag<'flag:false'>=false;answer=id;"), 0);
      check_equal(toad_script_get_num(ctx, "answer"), 42.0);
    }

    it("validates retained template patterns against dynamic strings") {
      check_equal(toad_script_run(ctx,
          "type Key=`key:${string}:${number}`;"
          "function key(k:Key):Key{return k;}"
          "function index(n:`id:${int64}`):string{return n;}"
          "function upper(s:Uppercase<string>):string{return s;}"
          "function dyn(s:string):any{return s;}errors=0;"), 0);
      check_equal(toad_script_run(ctx,
          "key(dyn('key:abc:-1.2e+3'));key(dyn('key::1'));upper(dyn('ABC'));"
          "index(dyn('id:-9223372036854775808'));index(dyn('id:9223372036854775807'));"
          "try{index(dyn('id:9223372036854775808'));}catch{errors++;}"
          "try{index(dyn('id:-9223372036854775809'));}catch{errors++;}"
          "try{key(dyn('key:abc:1.2e+'));}catch{errors++;}"
          "try{key(dyn('key:bad:'));}catch{errors++;}"
          "try{upper(dyn('Abc'));}catch{errors++;}"), 0);
      check_equal(toad_script_get_num(ctx, "errors"), 5.0);
    }

    it("rejects mismatched template values and bounds the cross product") {
      const char *bad[] = {
          "let s:`id:${number}`=`id:${'bad'}`;",
          "let s:`${'a'|'b'}${1|2}`='a3';",
          "let s:`${never}`='';",
          "let s:`${object}`='x';",
          "let s:Uppercase<number>='3';",
          "let s:Capitalize<'abc'>='abc';",
          "let s:`id:${int64}`='id:3.2';",
          "let s:`id:${int64}`='id:42junk';",
          "type A<T>=T extends `x${infer N extends number}`?N:never;let n:A<'x42'>=1;",
          "type A<T>=T extends `x${infer N extends number}`?N:never;let n:A<'x42oops'>=42;",
          "type Bad=1 extends 2?`${Missing}`:string;",
          "type A<T>={[K in keyof T as `get${Capitalize<K>}`]:T[K]};let a:A<{x:number}>={getX:'x'};",
      };
      for (size_t i = 0; i < sizeof(bad) / sizeof(*bad); ++i) {
        check_equal(toad_script_compile_ast(ctx, bad[i]), -1);
        check_contains(toad_script_get_error(ctx), "Type error");
      }
      check_equal(toad_script_compile_ast(ctx, "type Bad=`abc${string}"), -1);
      check_contains(toad_script_get_error(ctx), "Unterminated template literal type");
      check_equal(toad_script_compile_ast(ctx, "type Bad=`${}`;"), -1);
      check_equal(toad_script_compile_ast(ctx,
          "type Huge=`${boolean}${boolean}${boolean}${boolean}${boolean}${boolean}"
          "${boolean}${boolean}${boolean}${boolean}${boolean}${boolean}"
          "${boolean}${boolean}${boolean}${boolean}${boolean}${boolean}`;"), -1);
      check_contains(toad_script_get_error(ctx), "Type expansion limit exceeded");
    }

    it("matches concrete rest arguments contravariantly and infers omitted generator slots") {
      check_equal(toad_script_run(ctx,
          "type Out<F>=F extends (...xs:never[])=>infer R?R:never;"
          "type Accepts<F>=F extends (...xs:'ok'[])=>infer R?R:never;"
          "type Yield<F>=F extends AsyncGenerator<infer Y,any,any>?Y:never;"
          "function f(x:number,label:string):number{return x;}"
          "let a:Out<typeof f>=10;let b:Out<(x:string,...ns:number[])=>number>=10;"
          "let c:Accepts<(x:string)=>number>=10;let d:Yield<AsyncGenerator<number>>=12;"
          "sum=a+b+c+d;"),0);
      check_equal(toad_script_get_num(ctx,"sum"),42.0);
      check_equal(toad_script_compile_ast(ctx,
          "type Out<F>=F extends (...xs:never[])=>infer R?R:never;"
          "let value:Out<(s:string)=>number>='bad';"),-1);
      check_contains(toad_script_get_error(ctx),"expects 'number'");
      check_equal(toad_script_compile_ast(ctx,
          "type Out<F>=F extends (...xs:string[])=>infer R?R:never;"
          "let value:Out<(x:'only')=>number>=42;"),-1);
      check_contains(toad_script_get_error(ctx),"never");
      check_equal(toad_script_compile_ast(ctx,
          "type Out<F>=F extends (...xs:string[])=>infer R?R:never;"
          "let value:Out<(x:string,y:number)=>number>=42;"),-1);
    }

    it("binds infer locally and keeps literal and constrained candidates for each alternative") {
      check_equal(toad_script_run(ctx,
          "type U=string;type Field<T>=T extends {value:infer U extends number}?U:U;"
          "let amount:Field<{value:40}>=40;let tag:Field<{value:boolean}>='no';"
          "type PickValue<T>=T extends {reply:Promise<infer V[]>}?V:never;"
          "let inc:PickValue<{reply:Promise<number[]>}|{error:string}>=2;answer=amount+inc;"
          "type Nested<T>=T extends {row:infer R}?R extends {id:infer I}?I:never:never;"
          "let cell:Nested<{row:{id:42}}>=42;item=cell;"
          "type Across<T>=T extends [infer X,infer X]?X:never;"
          "let first:Across<['text',42]>='text';let second:Across<['text',42]>=42;other=second;"
          "type Skip=1 extends 1?42:2 extends infer V?V:never;let ok:Skip=42;"
          "type Values<T>={[K in keyof T as T[K] extends {n:infer V}?K:never]:"
          "T[K] extends {n:infer V}?V:never};"
          "let result:Values<{entry:{n:42};tag:string}>={entry:42};total=result.entry;"), 0);
      check_equal(toad_script_get_num(ctx, "answer"), 42.0);
      check_equal(toad_script_get_num(ctx, "item"), 42.0);
      check_equal(toad_script_get_num(ctx, "other"), 42.0);
      check_equal(toad_script_get_num(ctx, "total"), 42.0);
    }

    it("infers callable argument tuples, rest tails and return contracts across source changes") {
      check_equal(toad_script_run(ctx,
          "type Tail<T>=T extends [any,...infer R]?R:never;"
          "type Arguments<T>=T extends (...args:infer A)=>any?A:never;"
          "type Result<T>=T extends (...args:any[])=>infer V?V:never;"
          "function plus(prefix:string,...values:number[]):number{return values[0]+values[1];}"
          "let args:Arguments<typeof plus>=['answer',40,2];"
          "let row:Tail<[string,number,number]>=[40,2];"
          "let rest:Tail<[string,...number[]]>=[40,2];let zero:Tail<[string]>=[];"
          "let answer:Result<typeof plus>=plus(...args);"
          "function kept(n:Result<typeof plus>):Result<typeof plus>{return n+2;}"
          "function wrong():any{return 'bad';}errors=0;"), 0);
      check_equal(toad_script_run(ctx,
          "try{kept(wrong());}catch{errors++;}try{row[0]=wrong();}catch{errors++;}"
          "try{rest.push(wrong());}catch{errors++;}try{answer=wrong();}catch{errors++;}"
          "sum=kept(row[0]);total=rest[0]+rest[1];size=zero.length;"), 0);
      check_equal(toad_script_get_num(ctx, "answer"), 42.0);
      check_equal(toad_script_get_num(ctx, "sum"), 42.0);
      check_equal(toad_script_get_num(ctx, "total"), 42.0);
      check_equal(toad_script_get_num(ctx, "size"), 0.0);
      check_equal(toad_script_get_num(ctx, "errors"), 4.0);
    }

    it("applies declaration bounds to conditional patterns for aliases, classes and interfaces") {
      check_equal(toad_script_run(ctx,
          "class Box<T extends number>{constructor(public v:T){}}"
          "type Unbox<T>=T extends Box<infer V>?V:never;"
          "type Limit<T extends number>={v:T};type Read<T>=T extends Limit<infer V>?V:0;"
          "interface Entry<T>{entry:T;}type Value<T>=T extends Entry<infer V>?V:never;"
          "type Item<T>=T extends Array<infer V>?V:never;"
          "type Yielded<T>=T extends Generator<infer V,any,any>?V:never;"
          "let a:Unbox<Box<40>>=40;let b:Read<{v:2}>=2;let c:Read<{v:string}>=0;"
          "let x:Value<{entry:42}>=42;let y:Item<[string,42]>=42;"
          "let n:Yielded<Generator<42,void,number>>=42;"
          "answer=a+b+c;item=x;tuple=y;out=n;"), 0);
      check_equal(toad_script_get_num(ctx, "answer"), 42.0);
      check_equal(toad_script_get_num(ctx, "item"), 42.0);
      check_equal(toad_script_get_num(ctx, "tuple"), 42.0);
      check_equal(toad_script_get_num(ctx, "out"), 42.0);
    }

    it("rejects escaped inference variables and discards candidates from failed alternatives") {
      const char *bad[] = {
          "type A=infer X;",
          "type A=1 extends 1?42:infer X;",
          "type A<T>=T extends number?infer X:never;",
          "type A<T>=T extends {field:infer X}?X:X;",
          "type A<T>=T extends {field:infer X}?X:never;let x:X=1;",
          "type A<T>=T extends [infer H,...any[]]?H:never;let x:A<[42,'z']>=41;",
          "type A<T>=T extends [any,...infer R]?R:never;let x:A<[42,string]>=[42];",
          "type A<T>=T extends infer U?U:never;let x:A<never>=1;",
          "type A<T>=T extends {v:infer U extends number}?U:0;let x:A<{v:string}>='bad';",
          "type A<T>=T extends {v:infer U;kind:'a'}|{w:infer U}?U:never;"
          "let x:A<{v:number;kind:'b';w:string}>=42;",
          "type C<T extends number>={x:T};type A<T>=T extends C<infer U extends string>?U:0;",
          "type A=1 extends 2?(string extends infer M?M:M):1;",
          "type A<T>=T extends Promise<infer V>?V:never;let x:A<string>=42;",
      };
      for (size_t i = 0; i < sizeof(bad) / sizeof(*bad); ++i) {
        check_equal(toad_script_compile_ast(ctx, bad[i]), -1);
        check_contains(toad_script_get_error(ctx), "Type error");
      }
    }

    it("filters and renames mapped keys before projecting the original field type") {
      check_equal(toad_script_run(ctx,
          "type Row={readonly base?:number;fee:number;tag:string};"
          "type View<T>={-readonly [K in keyof T as K extends 'tag'?never:"
          "K extends 'base'?'amount':K]-?:T[K]};"
          "let view:View<Row>={amount:40,fee:2};view.amount+=view.fee;answer=view.amount;"
          "type Fields<T>={[K in keyof T as T[K] extends number?K:never]:T[K]};"
          "let values:Fields<Row>={fee:42};cost=values.fee;"
          "type Deep<T>={[K in keyof T as Exclude<K,'note'>]:T[K]['value']};"
          "let nested:Deep<{entry:{value:number};note:string}>={entry:42};item=nested.entry;"
          "type Two={[K in 'original' as 'left'|'right']:{source:K;n:number}};"
          "let pair:Two={left:{source:'original',n:20},right:{source:'original',n:22}};"
          "sum=pair.left.n+pair.right.n;"), 0);
      check_equal(toad_script_get_num(ctx, "answer"), 42.0);
      check_equal(toad_script_get_num(ctx, "cost"), 42.0);
      check_equal(toad_script_get_num(ctx, "item"), 42.0);
      check_equal(toad_script_get_num(ctx, "sum"), 42.0);
    }

    it("combines remapped values and retains their runtime checks after source replacement") {
      check_equal(toad_script_run(ctx,
          "type Merge<T>={[K in keyof T as 'v']:T[K]};"
          "let row:Merge<{amount:number;tag:string}>={v:'ok'};row.v=42;"
          "type Dict<T>={[K in keyof T as string]:T[K]};"
          "let dict:Dict<{amount:number;tag:string}>={count:42,name:'x'};"
          "type Fixed={[K in string as 'value']:number};let fixed:Fixed={value:42};"
          "function wrong():any{return false;}errors=0;"), 0);
      check_equal(toad_script_run(ctx,
          "try{row.v=wrong();}catch{errors++;}try{dict.anyKey=wrong();}catch{errors++;}"
          "try{fixed.value=wrong();}catch{errors++;}"
          "answer=row.v;count=dict.count;value=fixed.value;"), 0);
      check_equal(toad_script_get_num(ctx, "errors"), 3.0);
      check_equal(toad_script_get_num(ctx, "answer"), 42.0);
      check_equal(toad_script_get_num(ctx, "count"), 42.0);
      check_equal(toad_script_get_num(ctx, "value"), 42.0);
    }

    it("rejects invalid mapped keys, missing and readonly fields and unbound type references") {
      const char *bad[] = {
          "type Bad={[K in number]:string};",
          "type Bad<T>={[K in keyof T as 1]:T[K]};",
          "type Bad<T>={[K in keyof T as Missing]:T[K]};",
          "type Bad<T>={[K in keyof T as never]:Missing};",
          "type Bad=1 extends 2?{[K in 'a' as Missing]:K}:42;",
          "type A<T>={[K in keyof T as 'v']:T[K]};let a:A<{x:number}>={x:42};",
          "type A<T>={[K in keyof T as 'v']:T[K]};let a:A<{x:number}>={v:'ok'};",
          "type A<T>={[K in keyof T as 'v']:T[K]};let a:A<{readonly x:number}>={v:42};a.v=1;",
          "type A<T>={[K in keyof T as 'v']:T[K]};let a:A<{x?:number;y:string}>={};",
          "type A<T>={[K in keyof T as K]:T[K]};let k:K='x';",
          "type A<T>={[K in keyof T as Exclude<K,'x'>]:T[K]};let a:A<{x:number;y:string}>={y:'ok'};a.x;",
          "type Bad={[K in never]:Missing};",
          "type Bad=1 extends 2?Missing:42;",
          "type Bad=1 extends 2?typeof missing:42;",
          "type Bad=1 extends 2?{[K in 'a']:Missing}:42;",
          "type Bad<T>={[K in keyof T]:Missing};",
          "type D={[K in 'a'|'b']:K};let v:D={a:'b',b:'b'};",
          "type R={a:number}|{b:string};let k:keyof R='a';",
          "type R={a:number}|{b:string};let k:R['a']=1;",
          "type A<T>={[P in keyof T]-?:T[P]};let v:A<{x?:number}>={};",
          "type A<T>={[P in keyof T]-?:T[P]};let v:A<{x?:number}>={x:null};",
          "type A<T>={[P in keyof T]:T[P]};let v:A<{readonly x:number}>={x:1};v.x=2;",
          "type A<T>={readonly [P in keyof T]?:T[P]};let v:A<{x:number}>={};v.x=2;",
          "let v:{readonly [name:string]:number}={x:1};v.x=2;",
          "let v:{[name:string]:number}={x:'bad'};",
      };
      for (size_t i = 0; i < sizeof(bad) / sizeof(*bad); ++i) {
        check_equal(toad_script_compile_ast(ctx, bad[i]), -1);
        check_contains(toad_script_get_error(ctx), "Type error");
      }
      check_equal(toad_script_compile_ast(ctx, "type A={[x:number]:number};"), -1);
      check_contains(toad_script_get_error(ctx), "string index signature");
      check_equal(toad_script_compile_ast(ctx, "type A={[K in 'a']-:number};"), -1);
      check_contains(toad_script_get_error(ctx), "mapped modifier");
    }

    it("expands default arguments in aliases, interfaces, functions, arrows and generators") {
      check_equal(toad_script_run(ctx,
          "type Selected<T={amount:number},K extends keyof T=keyof T,V=T[K]>={key:K;value:V};"
          "interface Amount<T=number>{amount:T}"
          "interface Row<T=number,U=T[]> extends Amount<T>{fees:U}"
          "let source:Selected={key:'amount',value:40};let row:Row={amount:source.value,fees:[2]};"
          "function second<T=number,U=T>(a:T,b:U):U{return b;}"
          "let inferred:string=second(1,'ok');let explicit=second<number>(1,2);"
          "function exact<T=number,U extends T=T,K extends U=U>(x:K):T{return x;}"
          "function read<T=number>(x:any):T{return x;}"
          "let project=<T=number,U=T[]>(x:T,y:any):U=>y;"
          "let text:string[]=project('ok',['ok']);"
          "function* emit<T=number>(x:any):Generator<T,void,void>{yield x;}"
          "let iter=emit(row.amount);let step=iter.next();"
          "if(!step.done){answer=exact(step.value+explicit);}"), 0);
      check_equal(toad_script_get_num(ctx, "answer"), 42.0);
      check_equal(toad_script_run(ctx,
          "again=read(42);errors=0;try{read('bad');}catch{errors++;}"
          "try{project('ok',[42]);}catch{errors++;}"
          "try{emit('bad').next();}catch{errors++;}"), 0);
      check_equal(toad_script_get_num(ctx, "again"), 42.0);
      check_equal(toad_script_get_num(ctx, "errors"), 3.0);
    }

    it("rejects inconsistent defaults, reversed constraints and partial explicit lists") {
      const char *bad[] = {
          "type A<T extends number=string>=T;",
          "interface Row<T extends number=string>{value:T}",
          "function read<T extends number=string>(x:T):T{return x;}",
          "type Pair<T=U,U=number>={value:T};",
          "type Loop<T=T>=T;",
          "type Box<T=number>=T;let x:Box<number,string>=42;",
          "function second<T,U=T>(x:T,y:U):U{return y;}second<number>(42,'bad');",
          "function second<T,U,V=number>(x:T,y:U):U{return y;}second<number>(42,1);",
          "function read<T,U extends T=T>(x:T):U{return x;}",
          "function read<T extends number=number,U extends number=number>(x:U):T{return x;}",
          "function read<T=number,U extends T=T>(x:U):T{return x;}read('bad');",
      };
      for (size_t i = 0; i < sizeof(bad) / sizeof(*bad); ++i) {
        check_equal(toad_script_compile_ast(ctx, bad[i]), -1);
        check_contains(toad_script_get_error(ctx), "Type error");
      }
      check_equal(toad_script_compile_ast(ctx, "type Pair<T=number,U>={value:T};"), -1);
      check_contains(toad_script_get_error(ctx), "trailing type parameter");
    }

    it("narrows iterator payloads after testing done and checks operators on each branch") {
      check_equal(toad_script_run(ctx,
          "function* pair():Generator<number,string,void>{yield 40;return 'ok';}"
          "let it=pair();let item=it.next();let end=it.next();answer=0;"
          "if(!item.done){let n:number=item.value;answer+=n;}"
          "if(end.done===true){let label:string=end.value;answer+=label.length;}"), 0);
      check_equal(toad_script_get_num(ctx, "answer"), 42.0);
      const char *bad[] = {
          "function* gen():Generator<number,string>{yield 1;return 'a';}"
          "let step=gen().next();if(step.done){let n:number=step.value;}",
          "function* gen():Generator<number,string>{yield 1;return 'a';}"
          "let step=gen().next();if(!step.done){let s:string=step.value;}",
          "function* gen():Generator<number,void>{yield 1;}"
          "let step=gen().next();let n:number=step.value;",
      };
      for (size_t i = 0; i < sizeof(bad) / sizeof(*bad); ++i) {
        check_equal(toad_script_compile_ast(ctx, bad[i]), -1);
        check_contains(toad_script_get_error(ctx), "Type error");
      }
    }

    it("keeps the state of each escaped counter across program replacements") {
      check_equal(toad_script_run(ctx,
          "function makeCounter(){var count=0;return function(){count+=1;return count;};}"
          "a=makeCounter(); b=makeCounter(); first=a();"), 0);
      check_equal(toad_script_run_jit(ctx, "second=a(); independent=b();"), 0);
      check_equal(toad_script_compile_ast(ctx, "third=a();"), 0);
      check_equal(toad_script_exec_ast(ctx), 0);
      check_equal(toad_script_get_num(ctx, "first"), 1.0);
      check_equal(toad_script_get_num(ctx, "second"), 2.0);
      check_equal(toad_script_get_num(ctx, "third"), 3.0);
      check_equal(toad_script_get_num(ctx, "independent"), 1.0);
    }

    it("shares write-only and read captures among sibling closures") {
      check_equal(toad_script_run(ctx,
          "function make(n){"
          "  function read(){return n;}"
          "  var write=v=>{n=v;};"
          "  n+=1; return list(read,write,()=>n);"
          "}"
          "pair=make(10); get=pair[0]; put=pair[1]; peek=pair[2];"
          "initial=get(); put(42); latest=get()+peek();"), 0);
      check_equal(toad_script_get_num(ctx, "initial"), 11.0);
      check_equal(toad_script_get_num(ctx, "latest"), 84.0);
    }

    it("resolves both named and anonymous functions in the defining scope") {
      check_equal(toad_script_run(ctx,
          "let n=1; let f=()=>n; function read(){return n;}"
          "function caller(n){return read()+f();}"
          "n=3; x=caller(77);"), 0);
      check_equal(toad_script_get_num(ctx, "x"), 6.0);
    }

    it("shares captured lists and strings across nested calls and hash growth") {
      check_equal(toad_script_run(ctx,
          "function make(){var items=list();var text=\"\";"
          "  return x=>{items.push(x);text=text+x;return ()=>text.length+items.length();};"
          "}"
          "append=make(); previous=append(\"a\");"), 0);
      for (int i=0; i<100; ++i) {
        char name[32];
        snprintf(name, sizeof(name), "extra%d", i);
        toad_script_bind_num(ctx, name, i);
      }
      check_equal(toad_script_run(ctx, "latest=append(\"bc\"); result=previous()+latest();"), 0);
      check_equal(toad_script_get_num(ctx, "result"), 10.0);
    }
  }

  describe("run_jit") {

    it("should compare native strings by content in conditional branches") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_bind_func(ctx, "native_non_empty", native_string_value, "all");
      toad_script_bind_func(ctx, "native_empty", native_string_value, "");

      check_equal(toad_script_run_jit(
                      ctx,
                      "if (native_non_empty() == \"\") { non_empty = 0; } else { non_empty = 1; }"
                      "if (native_empty() != \"\") { empty = 0; } else { empty = 1; }"
                      "if (native_empty() != \"\" || native_non_empty() == \"all\") { either = 1; }"),
                  0);
      check_equal(toad_script_get_num(ctx, "non_empty"), 1.0);
      check_equal(toad_script_get_num(ctx, "empty"), 1.0);
      check_equal(toad_script_get_num(ctx, "either"), 1.0);
      toad_script_free(ctx);
    }

  }

  describe("async await syntax") {

    it("keeps method receivers, class parameters and super across a suspended plan") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      check_not_null(ctx);
      check_equal(toad_script_run(ctx,
          "class Base{constructor(public n:number){}"
          "*items():Generator<number>{yield this.n;}"
          "async plus(x:number):Promise<number>{await task.yield();return this.n+x;}}"
          "class Sub extends Base{async *rows():AsyncGenerator<number>{"
          "yield* super.items();yield await super.plus(2);}}"
          "class Box<T>{constructor(public value:T){}"
          "async *send<U>(x:U):AsyncGenerator<T,U>{yield this.value;return x;}"
          "static async *one<U>(x:U):AsyncGenerator<U>{yield x;}}"
          "let obj=new Sub(40);rows=obj.rows();items=obj.items();job=obj.plus(2);"
          "obj=new Sub(10);stream=new Box<number>(42).send<string>('ok');"
          "saved=(await rows.next()).value;"), 0);
      check_equal(toad_script_run_jit(ctx,
          "answer=(await rows.next()).value;kept=items.next().value;"
          "captured=await job;generic=(await stream.next()).value;"
          "result=(await stream.next()).value;"
          "for await(let n of Box.one(42)){fromStatic=n;}"), 0);
      check_equal(toad_script_get_num(ctx, "saved"), 40.0);
      check_equal(toad_script_get_num(ctx, "answer"), 42.0);
      check_equal(toad_script_get_num(ctx, "kept"), 40.0);
      check_equal(toad_script_get_num(ctx, "captured"), 42.0);
      check_equal(toad_script_get_num(ctx, "generic"), 42.0);
      check_equal(toad_script_get_str(ctx, "result"), "ok");
      check_equal(toad_script_get_num(ctx, "fromStatic"), 42.0);
      check_equal(toad_script_task_active_count(ctx), (size_t)0);
      toad_script_free(ctx);
    }

    it("distinguishes contextual async names from object methods and keeps generic signatures") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      check_not_null(ctx);
      check_equal(toad_script_run(ctx,
          "let counter={n:40,async(){return 1;},*steps(){yield this.n;this.n+=2;yield this.n;},"
          "async *\"read\"(){yield this.n;},async later(){await task.yield();return this.n;}};"
          "let it=counter.steps();first=it.next().value;last=it.next().value;"
          "current=(await counter.read().next()).value;later=await counter.later();"
          "named=counter.async();let o={async *one<T>(v:T):AsyncGenerator<T>{yield v;},"
          "id<T extends number>(v:T):T{return v;}};let copy={...o};let id=copy.id;"
          "let row=await copy.one<number>(42).next();"
          "if(!row.done){let n:number=row.value;answer=id<number>(n);}"), 0);
      check_equal(toad_script_get_num(ctx, "first"), 40.0);
      check_equal(toad_script_get_num(ctx, "last"), 42.0);
      check_equal(toad_script_get_num(ctx, "current"), 42.0);
      check_equal(toad_script_get_num(ctx, "later"), 42.0);
      check_equal(toad_script_get_num(ctx, "named"), 1.0);
      check_equal(toad_script_get_num(ctx, "answer"), 42.0);
      check_equal(toad_script_compile_ast(ctx,
          "let obj={id<T extends number>(x:T):T{return x;}};obj.id('bad');"), -1);
      check_equal(toad_script_compile_ast(ctx,
          "let obj={empty<T>():T[]{return [];}};let bad:string[]=obj.empty<number>();"), -1);
      check_equal(toad_script_compile_ast(ctx,
          "let obj={id<T>(x:T):T{return x;}};let copy={...obj};let f=copy.id;f<number>('bad');"), -1);
      check_equal(toad_script_compile_ast(ctx,
          "class C{async *items():AsyncGenerator<number,string,number>{yield 1;return 'ok';}}"
          "new C().items().next('bad');"), -1);
      check_contains(toad_script_get_error(ctx), "next expects");
      check_equal(toad_script_compile_ast(ctx,
          "class C{async getValue():Promise<number>{return 1;}}let x:string=await new C().getValue();"), -1);
      check_equal(toad_script_compile_ast(ctx, "class C{async constructor(){}}"), -1);
      check_equal(toad_script_compile_ast(ctx, "class C{async get length(){return 1;}}"), -1);
      check_equal(toad_script_compile_ast(ctx, "class C{*f(x=yield 1){}}"), -1);
      check_equal(toad_script_compile_ast(ctx, "class C{*f(){function g(){yield 1;}}}"), -1);
      check_equal(toad_script_compile_ast(ctx, "let obj={*f:1};"), -1);
      toad_script_free(ctx);
    }

    it("retains typed async generators across plans and awaits each result exactly once") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      check_not_null(ctx);
      check_equal(toad_script_run(ctx,
          "starts=0;async function* send(n:number):AsyncGenerator<number,string,number>{"
          "starts++;let input:number=yield Promise.resolve(n);yield n+input;"
          "return Promise.resolve('done');}iter=send(40);before=starts;"), 0);
      check_equal(toad_script_run_jit(ctx,
          "first=iter.next();item=await first;start=item.value;consumed=0;"
          "try{await first;}catch{consumed++;}"
          "answer=(await iter.next(2)).value;end=await iter.next();"
          "text=end.value;finished=end.done;again=(await iter.next()).done;"), 0);
      check_equal(toad_script_get_num(ctx, "before"), 0.0);
      check_equal(toad_script_get_num(ctx, "starts"), 1.0);
      check_equal(toad_script_get_num(ctx, "start"), 40.0);
      check_equal(toad_script_get_num(ctx, "consumed"), 1.0);
      check_equal(toad_script_get_num(ctx, "answer"), 42.0);
      check_equal(toad_script_get_str(ctx, "text"), "done");
      check_equal(toad_script_get_num(ctx, "finished"), 1.0);
      check_equal(toad_script_get_num(ctx, "again"), 1.0);
      check_equal(toad_script_task_active_count(ctx), (size_t)0);
      toad_script_free(ctx);
    }

    it("serializes resumes, captures sent values, and permits independent generators") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      check_not_null(ctx);
      check_equal(toad_script_set_task_capacity(ctx, 5), 0);
      check_equal(toad_script_run(ctx,
          "async function* row(n){await task.yield();let input=yield n;yield input.x;return n+1;}"
          "let left=row(1);let right=row(2);let data={x:42};"
          "let a=left.next();let b=left.next(data);let c=right.next();let d=left.next();"
          "data.x=0;let rows=await Promise.all([d,a,c,b]);"
          "end=rows[0].done;sum=rows[0].value+rows[1].value+rows[2].value;"
          "answer=rows[3].value;"), 0);
      check_equal(toad_script_get_num(ctx, "end"), 1.0);
      check_equal(toad_script_get_num(ctx, "sum"), 5.0);
      check_equal(toad_script_get_num(ctx, "answer"), 42.0);
      check_equal(toad_script_task_active_count(ctx), (size_t)0);
      toad_script_free(ctx);
    }

    it("awaits delegated values and closes async iterators on break or a pending throw") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      check_not_null(ctx);
      check_equal(toad_script_run_jit(ctx,
          "closed=0;async function* rows(){try{yield {x:40};yield {x:9};}"
          "finally{await task.yield();closed++;}}"
          "async function* source(){for await(const {x} of rows()){yield x;}}"
          "async function* outer(){yield* source();}"
          "total=0;for await(let v of outer()){total+=v;break;}"
          "async function* defaults(){let {x=yield Promise.resolve(2)}={};return x;}"
          "let iter=defaults();iterStart=(await iter.next()).value;"
          "fromDefault=(await iter.next(42)).value;"
          "function* values(){yield Promise.resolve(1);}"
          "for await(let v of values()){total+=v;}"
          "for await(let v of [Promise.resolve(1)]){total+=v;}"
          "async function* badClose(){try{yield 42;}finally{throw 'close';}}"
          "try{for await(let v of badClose()){throw v;}}catch(err){original=err;}"
          "try{for await(let v of badClose()){break;}}catch(err){closing=err;}"), 0);
      check_equal(toad_script_get_num(ctx, "total"), 42.0);
      check_equal(toad_script_get_num(ctx, "closed"), 1.0);
      check_equal(toad_script_get_num(ctx, "original"), 42.0);
      check_equal(toad_script_get_num(ctx, "iterStart"), 2.0);
      check_equal(toad_script_get_num(ctx, "fromDefault"), 42.0);
      check_equal(toad_script_get_str(ctx, "closing"), "close");
      check_equal(toad_script_task_active_count(ctx), (size_t)0);
      toad_script_free(ctx);
    }

    it("delivers rejected yields and returns to catch and forwards abrupt requests through yield star") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      check_not_null(ctx);
      check_equal(toad_script_run(ctx,
          "async function* values(){try{yield Promise.reject({code:40});}catch(err){yield err.code;}"
          "try{return Promise.reject(2);}catch(err){return err;}}"
          "let v=values();sum=(await v.next()).value+(await v.next()).value;"
          "async function* inner(){try{yield 1;}catch(err){yield err.code;}finally{yield 3;}}"
          "async function* outer(){return yield* inner();}"
          "let it=outer();let a=it.next();let b=it.throw({code:42});"
          "let c=it.return(Promise.resolve(4));let d=it.next();"
          "let steps=await Promise.all([a,b,c,d]);"
          "first=steps[0].value;recovered=steps[1].value;cleanup=steps[2].value;"
          "last=steps[3].value;done=steps[3].done;"
          "let fresh=inner();early=(await fresh.return(Promise.resolve(42))).value;"
          "try{await fresh.throw(22);}catch(err){late=err;}"), 0);
      check_equal(toad_script_get_num(ctx, "sum"), 42.0);
      check_equal(toad_script_get_num(ctx, "first"), 1.0);
      check_equal(toad_script_get_num(ctx, "recovered"), 42.0);
      check_equal(toad_script_get_num(ctx, "cleanup"), 3.0);
      check_equal(toad_script_get_num(ctx, "last"), 4.0);
      check_equal(toad_script_get_num(ctx, "done"), 1.0);
      check_equal(toad_script_get_num(ctx, "early"), 42.0);
      check_equal(toad_script_get_num(ctx, "late"), 22.0);
      check_equal(toad_script_task_active_count(ctx), (size_t)0);
      toad_script_free(ctx);
    }

    it("rejects cyclic delegation and synchronous reads without consuming a valid iterator") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      check_not_null(ctx);
      check_equal(toad_script_run(ctx,
          "async function* one(){yield* b;}async function* two(){yield* a;}"
          "let a=one();let b=two();try{await a.next();}catch(err){cycle=err;}"
          "async function* recursive(){try{yield* self;}catch{yield 42;}}"
          "let self=recursive();recovered=(await self.next()).value;"
          "async function* rows(){yield 42;}let it:any=rows();caught=0;"
          "try{for(let n of it){caught=-1;}}catch{caught++;}"
          "try{let copy=[...it];}catch{caught++;}answer=(await it.next()).value;"), 0);
      check_contains(toad_script_get_str(ctx, "cycle"), "wait on itself");
      check_equal(toad_script_get_num(ctx, "recovered"), 42.0);
      check_equal(toad_script_get_num(ctx, "caught"), 2.0);
      check_equal(toad_script_get_num(ctx, "answer"), 42.0);
      check_equal(toad_script_task_active_count(ctx), (size_t)0);
      toad_script_free(ctx);
    }

    it("unlinks cancelled requests and drains outstanding resumes during shutdown") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      check_not_null(ctx);
      check_equal(toad_script_set_task_capacity(ctx, 4), 0);
      check_equal(toad_script_run(ctx,
          "async function* gen(){await task.yield();yield 40;yield 2;}"
          "let i=gen();let a=i.next();let b=i.next();let c=i.next();"
          "cancelled=task.cancel(b);let results=await Promise.allSettled([a,b,c]);"
          "status=results[1].status;sum=0;"
          "for(const result of results){if(result.status==='fulfilled'){sum+=result.value.value;}}"), 0);
      check_equal(toad_script_get_num(ctx, "cancelled"), 1.0);
      check_equal(toad_script_get_str(ctx, "status"), "rejected");
      check_equal(toad_script_get_num(ctx, "sum"), 42.0);
      check_equal(toad_script_task_active_count(ctx), (size_t)0);
      check_equal(toad_script_run(ctx, "async function* slow(){await task.sleep(2000);yield 1;}"
          "let it=slow();it.next();it.next();it.return(42);"), 0);
      toad_script_free(ctx);
    }

    it("reuses the bounded task slots through many iterations without growing retained state") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      check_not_null(ctx);
      check_equal(toad_script_set_task_capacity(ctx, 2), 0);
      check_equal(toad_script_run(ctx,
          "async function* stream(){for(let i=0;i<8;i++){yield Promise.resolve(i);}}"), 0);
      check_equal(toad_script_compile_ast(ctx,
          "total=0;for await(const x of stream()){total+=x;}"), 0);
      toad_script_memory_stats_t warm, end;
      check_equal(toad_script_exec_ast(ctx), 0);
      check_equal(toad_script_get_memory_stats(ctx, &warm), 0);
      for (int i=0;i<128;++i) check_equal(toad_script_exec_ast(ctx), 0);
      check_equal(toad_script_get_memory_stats(ctx, &end), 0);
      check_equal(toad_script_get_num(ctx, "total"), 28.0);
      check_equal(toad_script_task_active_count(ctx), (size_t)0);
      check_equal(end.task_bytes, (size_t)0);
      check_equal(end.context_bytes, warm.context_bytes);
      toad_script_free(ctx);
    }

    it("checks async generator annotations, sent types, inferred results and iteration modes") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      check_not_null(ctx);
      check_equal(toad_script_run(ctx,
          "async function* rows<T>(x:T):AsyncGenerator<T,void,number>{yield x;}"
          "let it=rows<number>(42);let result=await it.next();"
          "if(!result.done){let n:number=result.value;answer=n;}"), 0);
      check_equal(toad_script_get_num(ctx, "answer"), 42.0);
      check_equal(toad_script_compile_ast(ctx, "async function* f():Generator<number>{yield 1;}"), -1);
      check_equal(toad_script_compile_ast(ctx, "function* f():AsyncGenerator<number>{yield 1;}"), -1);
      check_equal(toad_script_compile_ast(ctx,
          "async function* f():AsyncGenerator<number>{yield Promise.resolve('x');}"), -1);
      check_equal(toad_script_compile_ast(ctx,
          "async function* f():AsyncGenerator<number,string>{return Promise.resolve(42);}"), -1);
      check_equal(toad_script_compile_ast(ctx,
          "async function* f():AsyncGenerator<number,string,number>{return 'ok';}f().next('x');"), -1);
      check_equal(toad_script_compile_ast(ctx,
          "async function* f():AsyncGenerator<number,string>{return 'ok';}"
          "f().return(Promise.resolve(42));"), -1);
      check_equal(toad_script_compile_ast(ctx,
          "async function* f():AsyncGenerator<number>{yield 1;}for(let x of f()){}"), -1);
      check_equal(toad_script_compile_ast(ctx,
          "async function* f():AsyncGenerator<number>{yield 1;}function* g(){yield* f();}"), -1);
      check_equal(toad_script_compile_ast(ctx,
          "async function* f():AsyncGenerator<number>{yield 1;}"
          "for await(const x of f()){let s:string=x;}"), -1);
      check_equal(toad_script_compile_ast(ctx, "for await(let {x} in [{x:1}]){}"), -1);
      toad_script_free(ctx);
    }

    it("narrows allSettled payloads by status and keeps unguarded access nullable") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      check_not_null(ctx);
      check_equal(toad_script_run(ctx,
          "let rows=await Promise.allSettled([Promise.resolve({x:40}),Promise.reject({code:2})]);"
          "let a=rows[0];let b=rows[1];total=0;"
          "if(a.status!=='rejected'){let amount:number=a.value.x;total+=amount;}"
          "if(b.status==='rejected'){let code:number=b.reason.code;total+=code;}"), 0);
      check_equal(toad_script_get_num(ctx, "total"), 42.0);
      check_equal(toad_script_compile_ast(ctx,
          "let r=(await Promise.allSettled([Promise.resolve({x:42})]))[0];"
          "let amount:number=r.value.x;"), -1);
      check_contains(toad_script_get_error(ctx), "on null");
      check_equal(toad_script_compile_ast(ctx,
          "let r=(await Promise.allSettled([Promise.resolve({x:42})]))[0];"
          "if(r.status==='rejected'){let amount:number=r.value.x;}"), -1);
      check_contains(toad_script_get_error(ctx), "on null");
      check_equal(toad_script_compile_ast(ctx,
          "let r=(await Promise.allSettled([Promise.resolve({x:42})]))[0];"
          "if(r.status==='fulfilled'){let amount:string=r.value.x;}"), -1);
      check_contains(toad_script_get_error(ctx), "string");
      toad_script_free(ctx);
    }

    it("runs a Promise executor synchronously and settles exactly once") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_BARE);
      check_not_null(ctx);
      check_equal(toad_script_run(ctx,
          "order=0;let value={n:42};"
          "let p=new Promise<{n:number}>((resolve,reject)=>{"
          "  order=1;resolve(value);value.n=0;reject('late');throw 'ignored';"
          "});"
          "seen=order;answer=(await p).n;"
          "try{await new Promise((ok,fail)=>{fail({code:42});ok(0);});}catch(e){reason=e.code;}"
          "try{await new Promise(()=>{throw {code:42};});}catch(e){exception=e.code;}"
          "empty=await new Promise<void>(r=>r());"
          "winner=await Promise.race([new Promise(r=>r(42)),7]);"), 0);
      check_equal(toad_script_get_num(ctx, "seen"), 1.0);
      check_equal(toad_script_get_num(ctx, "answer"), 42.0);
      check_equal(toad_script_get_num(ctx, "reason"), 42.0);
      check_equal(toad_script_get_num(ctx, "exception"), 42.0);
      check_equal(toad_script_get_num(ctx, "winner"), 42.0);
      check_equal(toad_script_task_active_count(ctx), (size_t)0);
      toad_script_free(ctx);
    }

    it("settles from a saved resolver across programs, even when a slot is reused") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_BARE);
      check_not_null(ctx);
      check_equal(toad_script_set_task_capacity(ctx, 1), 0);
      check_equal(toad_script_run(ctx, "let save:any;p=new Promise<number>(r=>{save=r;});"), 0);
      check_equal(toad_script_task_active_count(ctx), (size_t)1);
      check_equal(toad_script_run(ctx, "save(40);first=await p;"), 0);
      check_equal(toad_script_get_num(ctx, "first"), 40.0);
      check_equal(toad_script_run_jit(ctx, "let finish:any;q=new Promise<number>(r=>{finish=r;});"), 0);
      check_equal(toad_script_run(ctx, "save(0);finish(42);again=await q;"), 0);
      check_equal(toad_script_get_num(ctx, "again"), 42.0);
      check_equal(toad_script_run(ctx, "let cancelled:any;p=new Promise(r=>{cancelled=r;});"
          "ok=task.cancel(p);try{await p;}catch(e){error=e;}"
          "cancelled(1);reuse=await new Promise(r=>r(42));"), 0);
      check_equal(toad_script_get_num(ctx, "ok"), 1.0);
      check_contains(toad_script_get_str(ctx, "error"), "cancelled");
      check_equal(toad_script_get_num(ctx, "reuse"), 42.0);
      check_equal(toad_script_task_active_count(ctx), (size_t)0);
      toad_script_free(ctx);
    }

    it("publishes a delayed settlement before the next race and adopts handles once") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_BARE);
      check_not_null(ctx);
      check_equal(toad_script_run(ctx,
          "let done:any;let p=new Promise<number>(r=>{done=r;});"
          "done(42);winner=await Promise.race([p,7]);"
          "async function later(){await task.yield();return 40;}"
          "let child=later();let parent=new Promise<number>(r=>r(child));"
          "try{await child;}catch(e){claimed=e;}"
          "answer=await parent.then(n=>n+2);"
          "let q=new Promise<number>(r=>{done=r;});done(Promise.reject({code:42}));"
          "try{await q;}catch(e){rejected=e.code;}"
          "let nested=new Promise<number>(r=>{done=r;});"
          "timer.after(1,()=>done(later()));after=await nested;"), 0);
      check_equal(toad_script_get_num(ctx, "winner"), 42.0);
      check_contains(toad_script_get_str(ctx, "claimed"), "consumed");
      check_equal(toad_script_get_num(ctx, "answer"), 42.0);
      check_equal(toad_script_get_num(ctx, "rejected"), 42.0);
      check_equal(toad_script_get_num(ctx, "after"), 40.0);
      check_equal(toad_script_task_active_count(ctx), (size_t)0);
      toad_script_free(ctx);
    }

    it("rejects self-resolution and cycles through another Promise or its continuation") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_BARE);
      check_not_null(ctx);
      check_equal(toad_script_set_task_capacity(ctx, 2), 0);
      check_equal(toad_script_run(ctx,
          "let a:any;let b:any;let p=new Promise(r=>{a=r;});a(p);"
          "try{await p;}catch(e){direct=e;}"
          "p=new Promise(r=>{a=r;});let q=new Promise(r=>{b=r;});a(q);b(p);"
          "try{await p;}catch(e){mutual=e;}"
          "p=new Promise(r=>{a=r;});let chain=p.then(x=>x);a(chain);"
          "try{await chain;}catch(e){linked=e;}"
          "answer=await new Promise(r=>r(Promise.resolve(42)));"), 0);
      check_contains(toad_script_get_str(ctx, "direct"), "cyclic");
      check_contains(toad_script_get_str(ctx, "mutual"), "cyclic");
      check_contains(toad_script_get_str(ctx, "linked"), "cyclic");
      check_equal(toad_script_get_num(ctx, "answer"), 42.0);
      check_equal(toad_script_task_active_count(ctx), (size_t)0);
      toad_script_free(ctx);
    }

    it("types the executor from its context and checks the payload of a dynamic handle") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_BARE);
      check_not_null(ctx);
      check_equal(toad_script_run(ctx,
          "type Reply<T>=Promise<{value:T}>;"
          "let later:any;function make<T>(v:T):Reply<T>{return new Promise(r=>{later=r;});}"
          "let p=make<number>(42);later({value:'bad'});"
          "try{await p;}catch(e){bad=e;}"
          "let raw:any=Promise.resolve('bad');"
          "try{await Promise.resolve<number>(raw);}catch(e){wrong=e;}"
          "let other:Reply<number>=new Promise(r=>r({value:42}));answer=(await other).value;"
          "let delayed=new Promise<int64>(r=>timer.after(1,()=>r(42)));value=await delayed;"
          "await Promise.resolve<void>();"), 0);
      check_contains(toad_script_get_str(ctx, "bad"), "value expects 'number'");
      check_contains(toad_script_get_str(ctx, "wrong"), "expects 'number'");
      check_equal(toad_script_get_num(ctx, "answer"), 42.0);
      check_equal(toad_script_get_num(ctx, "value"), 42.0);
      toad_script_free(ctx);
    }

    it("checks Promise batches on sets and typed arrays without widening array assignments") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_BARE);
      check_not_null(ctx);
      int rc = toad_script_run(ctx,
          "let s:set=set(40,2,2);let a=await Promise.all<number>(s);"
          "sum=a[0]+a[1];let b=await Promise.all<number>(typed.i32([2,40]));total=b[0]+b[1];"
          "let t=await Promise.allSettled<[number,string?]>([42]);size=t.length;"
          "let p=Promise.resolve(42);let values:any=set(p,'bad');"
          "try{Promise.all<number>(values);}catch(err){wrong=err;}available=await p;"
          "let raw:any=set(40,2);try{let listOnly:number[]=raw;}catch(err){badList=err;}");
      if (rc) fprintf(stderr, "Typed Promise batches: %s\n", toad_script_get_error(ctx));
      check_equal(rc, 0);
      check_equal(toad_script_get_num(ctx, "sum"), 42.0);
      check_equal(toad_script_get_num(ctx, "total"), 42.0);
      check_equal(toad_script_get_num(ctx, "size"), 1.0);
      check_equal(toad_script_get_num(ctx, "available"), 42.0);
      check_contains(toad_script_get_str(ctx, "wrong"), "Promise input[1]");
      check_contains(toad_script_get_str(ctx, "badList"), "number[]");
      toad_script_free(ctx);
    }

    it("supports explicit Promise element and tuple arguments without copying task identity") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_BARE);
      check_not_null(ctx);
      check_equal(toad_script_run_jit(ctx,
          "let single=Promise.resolve<int64>(42);"
          "let same=Promise.resolve<number>(single);identity=await same;"
          "try{await single;}catch(e){consumed=e;}"
          "let a:number[]=await Promise.all<number>([Promise.resolve(40),2]);total=a[0]+a[1];"
          "let b:[number,string]=await Promise.all<[number,string]>([Promise.resolve(42),'ok']);"
          "label=b[1];let results=await Promise.allSettled<number>([Promise.reject<number>('bad'),42]);"
          "reason=results[0].reason;anyValue=await Promise.any<number>([Promise.reject('bad'),42]);"
          "first=await Promise.race<number>([Promise.resolve(42),1]);"), 0);
      check_equal(toad_script_get_num(ctx, "identity"), 42.0);
      check_contains(toad_script_get_str(ctx, "consumed"), "consumed");
      check_equal(toad_script_get_num(ctx, "total"), 42.0);
      check_equal(toad_script_get_str(ctx, "label"), "ok");
      check_equal(toad_script_get_str(ctx, "reason"), "bad");
      check_equal(toad_script_get_num(ctx, "anyValue"), 42.0);
      check_equal(toad_script_get_num(ctx, "first"), 42.0);
      toad_script_free(ctx);
    }

    it("uses ordinary closures, methods, spreads and suspended arguments as executors") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_BARE);
      check_not_null(ctx);
      check_equal(toad_script_run(ctx,
          "function deliver(r:(v:number)=>void){r(42);}"
          "class Sender{send(r){r(42);}}let sender=new Sender();"
          "let inputs:any=[deliver];a=await new Promise<number>(...inputs);"
          "b=await new Promise<number>(sender.send);"
          "function* pick(){return new Promise<number>(yield 1);}"
          "let it=pick();it.next();c=await it.next(deliver).value;"
          "let fn=await new Promise<(n:number)=>number>(r=>{let x=40;r((n:number):number=>n+x);});"
          "d=fn(2);{class Promise{constructor(public x:number){}}shadow=new Promise(42).x;}"), 0);
      check_equal(toad_script_get_num(ctx, "a"), 42.0);
      check_equal(toad_script_get_num(ctx, "b"), 42.0);
      check_equal(toad_script_get_num(ctx, "c"), 42.0);
      check_equal(toad_script_get_num(ctx, "d"), 42.0);
      check_equal(toad_script_get_num(ctx, "shadow"), 42.0);
      toad_script_free(ctx);
    }

    it("specializes Promise callbacks independently on both completion paths") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_BARE);
      check_not_null(ctx);
      int rc = toad_script_run(ctx,
          "function id<T>(n:T):T{return n;}"
          "function wrap<T>(v:T):{value:T}{return {value:v};}"
          "class Box{keep<T>(v:T):T{return v;}}let box=new Box();"
          "let v:number=await Promise.resolve(40).then(id).then<number>(x=>Promise.resolve(x+2));"
          "a=v;b=(await Promise.resolve(42).then(wrap)).value;"
          "c=await Promise.reject<number>(40).then<string,number>(x=>'ok',e=>e+2);"
          "d=await Promise.reject(42).catch<number>(id);"
          "bound=await Promise.resolve(42).then<number>(box.keep);"
          "let passthrough:number=await Promise.resolve(42).then(null,id);f=passthrough;"
          "let x:void=await Promise.resolve(42).then<void>(v=>{});empty=x==null;");
      if (rc) fprintf(stderr, "Specialized Promise callbacks: %s\n", toad_script_get_error(ctx));
      check_equal(rc, 0);
      const char *names[] = {"a", "b", "c", "d", "bound", "f", NULL};
      for (const char **p = names; *p; ++p)
        check_equal(toad_script_get_num(ctx, *p), 42.0);
      check_equal(toad_script_get_num(ctx, "empty"), 1.0);
      toad_script_free(ctx);
    }

    it("checks dynamic fulfillment before the next continuation and keeps types after a reload") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_BARE);
      check_not_null(ctx);
      check_equal(toad_script_run(ctx,
          "let calls=0;let wrong:any=x=>Promise.resolve({amount:'bad'});"
          "function read<T>(v:T):Promise<T>{return Promise.resolve(v).then<T>(x=>x);}"
          "function keep<T>(v:T):T{return v;}"
          "let pending:Promise<number>=read<number>(42);"), 0);
      check_equal(toad_script_run_jit(ctx,
          "answer=await pending.then(keep);"
          "try{await Promise.resolve(1).then<{amount:number}>(wrong).then(v=>{calls++;});}"
          "catch(e){first=e;}"
          "try{await Promise.reject(0).catch<number>(wrong).then(v=>{calls++;});}"
          "catch(e){second=e;}"), 0);
      check_equal(toad_script_get_num(ctx, "answer"), 42.0);
      check_equal(toad_script_get_num(ctx, "calls"), 0.0);
      check_contains(toad_script_get_str(ctx, "first"), "amount expects 'number'");
      check_contains(toad_script_get_str(ctx, "second"), "expects 'number'");
      check_equal(toad_script_task_active_count(ctx), (size_t)0);
      toad_script_free(ctx);
    }

    it("checks explicit Promise pass-through types before downstream callbacks") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_BARE);
      check_not_null(ctx);
      if (!ctx) return;
      int rc = toad_script_run(ctx,
          "let value:any='wrong',handler:any=null,calls=0;"
          "try{await Promise.resolve(value).then<number>().then(n=>{calls++;});}"
          "catch(e){missing=e;}"
          "try{await Promise.resolve(value).then<number>(null);}catch(e){explicitNull=e;}"
          "try{await Promise.resolve(value).then<number>(handler);}catch(e){dynamicNull=e;}"
          "try{await Promise.reject('unchanged').then<number,string>(null,null);}"
          "catch(e){rejection=e;}"
          "let n:number=await Promise.resolve(42).then<number>(null);"
          "answer=await Promise.resolve(n).catch<string>(e=>'error');");
      if (rc) fprintf(stderr, "Promise pass-through: %s\n", toad_script_get_error(ctx));
      check_equal(rc, 0);
      check_equal(toad_script_get_num(ctx, "calls"), 0.0);
      check_contains(toad_script_get_str(ctx, "missing"), "expects 'number'");
      check_contains(toad_script_get_str(ctx, "explicitNull"), "expects 'number'");
      check_contains(toad_script_get_str(ctx, "dynamicNull"), "expects 'number'");
      check_equal(toad_script_get_str(ctx, "rejection"), "unchanged");
      check_equal(toad_script_get_num(ctx, "answer"), 42.0);
      check_equal(toad_script_task_active_count(ctx), (size_t)0);
      toad_script_free(ctx);
    }

    it("selects spread Promise callbacks using the expanded argument list") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_BARE);
      check_not_null(ctx);
      if (!ctx) return;
      check_equal(toad_script_run(ctx,
          "function keep<T>(x:T):T{return x;}"
          "let none=[],one=[null];"
          "a=await Promise.resolve(42).then(...none,keep);"
          "b=await Promise.reject(42).then(...one,keep);"
          "c=await Promise.resolve(40).then(...[x=>x+2]);"
          "d=await Promise.reject(40).catch(...[x=>x+2]);"), 0);
      check_equal(toad_script_get_num(ctx, "a"), 42.0);
      check_equal(toad_script_get_num(ctx, "b"), 42.0);
      check_equal(toad_script_get_num(ctx, "c"), 42.0);
      check_equal(toad_script_get_num(ctx, "d"), 42.0);
      check_equal(toad_script_task_active_count(ctx), (size_t)0);
      toad_script_free(ctx);
    }

    it("rejects incompatible generic continuations and invalid result arguments") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_BARE);
      check_not_null(ctx);
      const char *invalid[] = {
        "Promise.resolve(1).then<number>(x=>'bad');",
        "Promise.resolve(1).then<number>(x=>Promise.resolve('bad'));",
        "Promise.reject(1).then<string,number>(x=>'ok',x=>'bad');",
        "Promise.reject(1).catch<number>(e=>'bad');",
        "Promise.resolve(1).then<string>();",
        "Promise.resolve(1).then<number>(...[x=>x]);",
        "let v:any='a';let wrong:string=await Promise.resolve(v).then<number>(null);",
        "Promise.resolve(1).then<number,string,number>(x=>x);",
        "Promise.reject(1).catch<string,number>(x=>x);",
        "Promise.resolve(1).finally<number>(()=>0);",
        "function id<T>(v:T):T{return v;}let n:string=await Promise.resolve(42).then(id);",
        "function id<T extends string>(v:T):T{return v;}Promise.resolve(42).then(id);"
      };
      for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
        int rc = toad_script_compile_ast(ctx, invalid[i]);
        if (rc == 0) fprintf(stderr, "Unexpectedly accepted %s\n", invalid[i]);
        check_equal(rc, -1);
      }
      toad_script_free(ctx);
    }

    it("rejects invalid Promise contracts and executor signatures before execution") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_BARE);
      check_not_null(ctx);
      const char *invalid[] = {
        "let n:number=await new Promise<number>(r=>r('bad'));",
        "let n:string=await new Promise<number>(r=>r(42));",
        "new Promise<number>(r=>r());",
        "new Promise<number>(r=>r(Promise.resolve('bad')));",
        "new Promise<number>(3);",
        "new Promise<number>();",
        "new Promise<number>((resolve,reject,extra)=>resolve(42));",
        "new Promise<number>(function*(){yield 42;});",
        "new Promise<number,string>(r=>r(42));",
        "let p:Promise<number>=new Promise(r=>r('bad'));",
        "function make():Promise<number>{return new Promise(r=>r('bad'));}",
        "function use(x:Promise<number>){}use(new Promise(r=>r('bad')));",
        "Promise.resolve<number>('x');",
        "let p:Promise<number>=Promise.reject<string>('x');",
        "Promise.resolve<number,string>(42);",
        "Promise.all<number>([42,'bad']);",
        "Promise.all<[number,string]>([42,1]);",
        "Promise.race<number>([Promise.resolve('x'),1]);"
      };
      for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
        int rc = toad_script_compile_ast(ctx, invalid[i]);
        if (rc == 0) fprintf(stderr, "Unexpectedly accepted %s\n", invalid[i]);
        check_equal(rc, -1);
      }
      toad_script_free(ctx);
    }

    it("releases specialized continuations and loop captures when reusing an AST") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_BARE);
      check_not_null(ctx);
      check_equal(toad_script_set_task_capacity(ctx, 4), 0);
      check_equal(toad_script_compile_ast(ctx,
          "function id<T>(v:T):T{return v;}"
          "let rows=list();"
          "for(let i=0,j=20;i<2;i++,j++){rows.push(()=>i+j);}"
          "let a=rows[0](),b=rows[1]();"
          "let p=Promise.resolve(a).then<number>(id),q=Promise.reject(b).catch<number>(id);"
          "let values=Array.of<number>(await p,await q);"
          "answer=values.map<number>(id).reduce<number>((s,n)=>s+n,0);"), 0);
      toad_script_memory_stats_t warm, end;
      for (int i = 0; i < 16; ++i) check_equal(toad_script_exec_ast(ctx), 0);
      check_equal(toad_script_get_memory_stats(ctx, &warm), 0);
      for (int i = 0; i < 512; ++i) check_equal(toad_script_exec_ast(ctx), 0);
      check_equal(toad_script_get_memory_stats(ctx, &end), 0);
      check_equal(toad_script_get_num(ctx, "answer"), 42.0);
      check_equal(toad_script_task_active_count(ctx), (size_t)0);
      check_equal(end.task_bytes, (size_t)0);
      check_equal(end.context_bytes, warm.context_bytes);
      toad_script_free(ctx);
    }

    it("reuses one constructor slot and releases resolver closures between compiled executions") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_BARE);
      check_not_null(ctx);
      check_equal(toad_script_set_task_capacity(ctx, 1), 0);
      check_equal(toad_script_compile_ast(ctx,
          "let done:any;let p=new Promise<number>(r=>{done=r;});done(42);answer=await p;"), 0);
      toad_script_memory_stats_t warm, end;
      for (int i = 0; i < 8; ++i) check_equal(toad_script_exec_ast(ctx), 0);
      check_equal(toad_script_get_memory_stats(ctx, &warm), 0);
      for (int i = 0; i < 1024; ++i) check_equal(toad_script_exec_ast(ctx), 0);
      check_equal(toad_script_get_memory_stats(ctx, &end), 0);
      check_equal(toad_script_get_num(ctx, "answer"), 42.0);
      check_equal(toad_script_task_active_count(ctx), (size_t)0);
      check_equal(end.task_bytes, (size_t)0);
      check_equal(end.context_bytes, warm.context_bytes);
      toad_script_free(ctx);
    }

    it("preserves input order, snapshots, and repeated handles in Promise.all") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      check_not_null(ctx);
      check_equal(toad_script_set_task_capacity(ctx, 3), 0);
      check_equal(toad_script_run(ctx,
          "async function later(x) { await task.yield(); return x; }"
          "p=later(20); q=Promise.resolve(1); batch=[p,q,p,1];"
          "combined=Promise.all(batch);batch[3]=100;"
          "r=await combined; total=r[0]+r[1]+r[2]+r[3];"
          "consumed=0;try { await p; } catch(err) { consumed=1; }"
          "again=await Promise.all([later(20),later(22)]);"
          "sum=again[0]+again[1];"), 0);
      check_equal(toad_script_get_num(ctx, "total"), 42.0);
      check_equal(toad_script_get_num(ctx, "consumed"), 1.0);
      check_equal(toad_script_get_num(ctx, "sum"), 42.0);
      check_equal(toad_script_task_active_count(ctx), (size_t)0);
      toad_script_free(ctx);
    }

    it("propagates structured rejection and returns settled outcomes in order") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      check_not_null(ctx);
      check_equal(toad_script_run_jit(ctx,
          "async function wrap(v){return Promise.resolve(v);}"
          "all=await Promise.allSettled([wrap(20), Promise.reject({code:22}), 7]);"
          "a=all[0].value+all[1].reason.code; b=all[2].value;"
          "statuses=all[0].status+','+all[1].status;"
          "x=try {await Promise.all([Promise.reject({code:42}),5]);} catch(err){err.code;};"
          "y=await Promise.any([Promise.reject(0),wrap(42)]);"
          "z=try {await Promise.any([Promise.reject(20),Promise.reject(22)]);}"
          "catch(err){err.errors[0]+err.errors[1];};"), 0);
      check_equal(toad_script_get_num(ctx, "a"), 42.0);
      check_equal(toad_script_get_num(ctx, "b"), 7.0);
      check_equal(toad_script_get_str(ctx, "statuses"), "fulfilled,rejected");
      check_equal(toad_script_get_num(ctx, "x"), 42.0);
      check_equal(toad_script_get_num(ctx, "y"), 42.0);
      check_equal(toad_script_get_num(ctx, "z"), 42.0);
      toad_script_free(ctx);
    }

    it("settles races on the first completion and disposes the loser independently") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      check_not_null(ctx);
      check_equal(toad_script_set_task_capacity(ctx, 3), 0);
      check_equal(toad_script_run(ctx,
          "async function slow(){ await task.sleep(2000);return 1; }"
          "async function quick(){ await task.yield();return 42; }"
          "loser=slow(); result=await Promise.race([loser,quick()]);"
          "cancelled=task.cancel(loser);"
          "tick=await quick();"
          "a=await Promise.all([quick(),quick()]); count=a.length;"), 0);
      check_equal(toad_script_get_num(ctx, "result"), 42.0);
      check_equal(toad_script_get_num(ctx, "cancelled"), 1.0);
      check_equal(toad_script_get_num(ctx, "count"), 2.0);
      toad_script_free(ctx);
    }

    it("rolls back partial claims, blocks double consumption and handles empty inputs") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      check_not_null(ctx);
      check_equal(toad_script_run(ctx,
          "taken=Promise.resolve(1); used=await taken;"
          "ok=Promise.resolve(42); invalid=0;"
          "try { Promise.all([ok,taken]); } catch(err) { invalid=1; }"
          "identity=await Promise.resolve(ok);"
          "empty=await Promise.all([]); length=empty.length;"
          "errors=try {await Promise.any([]);} catch(err){err.errors.length;};"
          "race=0;try{Promise.race([]);}catch(err){race=1;}"
          "scalar=0;try{Promise.all(1);}catch(err){scalar=1;}"
          "async function delay(){await task.sleep(2000);return 0;}"
          "cancelled=delay(); task.cancel(cancelled);"
          "finals=await Promise.allSettled([cancelled]); state=finals[0].status;"), 0);
      check_equal(toad_script_get_num(ctx, "invalid"), 1.0);
      check_equal(toad_script_get_num(ctx, "identity"), 42.0);
      check_equal(toad_script_get_num(ctx, "length"), 0.0);
      check_equal(toad_script_get_num(ctx, "errors"), 0.0);
      check_equal(toad_script_get_num(ctx, "race"), 1.0);
      check_equal(toad_script_get_num(ctx, "scalar"), 1.0);
      check_equal(toad_script_get_str(ctx, "state"), "rejected");
      toad_script_free(ctx);
    }

    it("claims a group atomically and releases it on cancellation or context close") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      check_not_null(ctx);
      check_equal(toad_script_set_task_capacity(ctx, 3), 0);
      check_equal(toad_script_run(ctx,
          "async function slow(){ await task.sleep(2000);return 1; }"
          "a=slow(); b=Promise.all([a]);"
          "busy=0;try{await a;}catch(err){busy=1;}"
          "task.cancel(b);stop=0;try{await b;}catch(err){stop=1;}"
          "async function tick(){await task.yield();return 42;}"
          "task.cancel(a);v=await tick();"
          "pending=Promise.allSettled([slow(),slow()]);"), 0);
      check_equal(toad_script_get_num(ctx, "busy"), 1.0);
      check_equal(toad_script_get_num(ctx, "stop"), 1.0);
      check_equal(toad_script_get_num(ctx, "v"), 42.0);
      toad_script_free(ctx);
    }

    it("adopts asynchronous continuations and preserves outcomes through finally") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      check_not_null(ctx);
      int rc = toad_script_run(ctx,
          "runs=0;async function inc(v){await task.yield();return v+1;}"
          "a=await Promise.resolve(20).then(v=>inc(v)).then(v=>v*2)"
          ".catch(e=>0).finally(()=>{runs++;return 0;});"
          "b=await Promise.reject({code:41}).finally(()=>{runs++;})"
          ".catch(e=>Promise.resolve(e.code+1));"
          "c=await Promise.reject(41).then(null,x=>x+1);"
          "d=await Promise.resolve(1).finally(()=>Promise.reject(42)).catch(e=>e);"
          "thrown=await Promise.resolve(1).then(x=>{throw 42;}).catch(err=>err);"
          "f=await Promise.race([Promise.resolve(42),5]);"
          "class Doubler { twice(v){return v*2;} }"
          "doubler=new Doubler();bound=await Promise.resolve(21).then(doubler.twice);");
      if (rc) fprintf(stderr, "Promise chain failed: %s\n", toad_script_get_error(ctx));
      check_equal(rc, 0);
      check_equal(toad_script_get_num(ctx, "a"), 42.0);
      check_equal(toad_script_get_num(ctx, "b"), 42.0);
      check_equal(toad_script_get_num(ctx, "c"), 42.0);
      check_equal(toad_script_get_num(ctx, "d"), 42.0);
      check_equal(toad_script_get_num(ctx, "thrown"), 42.0);
      check_equal(toad_script_get_num(ctx, "f"), 42.0);
      check_equal(toad_script_get_num(ctx, "bound"), 42.0);
      check_equal(toad_script_get_num(ctx, "runs"), 2.0);
      check_equal(toad_script_task_active_count(ctx), (size_t)0);
      toad_script_free(ctx);
    }

    it("awaits iterator close and preserves labelled exits across async generator requests") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      check_not_null(ctx);
      check_equal(toad_script_run(ctx,
          "closed=0;async function* stream(){try{yield 1;yield 2;}finally{await task.yield();closed++;}}"
          "sum=0;outer:for(let i=0;i<3;i++){for await(let v of stream()){"
          "sum+=v;if(i==1)break outer;continue outer;}sum+=100;}atExit=closed;"
          "async function* source(){outer:for(let i=0;i<3;i++){for(let j=0;j<2;j++){"
          "try{if(i==2)break outer;continue outer;}finally{yield i;}}yield 90;}return 42;}"
          "let it=source();let x=await it.next();let y=await it.next();"
          "let z=await it.next();let end=await it.next();"
          "a=x.value;b=y.value;c=z.value;answer=end.value;"), 0);
      check_equal(toad_script_get_num(ctx, "sum"), 2.0);
      check_equal(toad_script_get_num(ctx, "atExit"), 2.0);
      check_equal(toad_script_get_num(ctx, "closed"), 2.0);
      check_equal(toad_script_get_num(ctx, "a"), 0.0);
      check_equal(toad_script_get_num(ctx, "b"), 1.0);
      check_equal(toad_script_get_num(ctx, "c"), 2.0);
      check_equal(toad_script_get_num(ctx, "answer"), 42.0);
      toad_script_free(ctx);
    }

    it("projects Awaited and conditional types inside async frames") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      check_not_null(ctx);
      check_equal(toad_script_run(ctx,
          "async function read<T>(v:T):Promise<Awaited<T>>{return await v;}"
          "async function take<T>(v:T):Promise<T extends {n:infer V}?V:never>{"
          "await task.yield();return v.n;}"
          "let a:number=await read<Promise<number>>(Promise.resolve(40));"
          "let b:number=await take({n:2});answer=a+b;"), 0);
      check_equal(toad_script_get_num(ctx, "answer"), 42.0);
      check_equal(toad_script_compile_ast(ctx,
          "async function f<T>(v:T):Promise<Awaited<T>>{return await v;}"
          "let n:number=await f<Promise<string>>(Promise.resolve('bad'));"), -1);
      check_contains(toad_script_get_error(ctx), "number");
      toad_script_free(ctx);
    }

    it("distinguishes Promise producers from async bodies and infers awaited tuples") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      check_not_null(ctx);
      int rc = toad_script_run(ctx,
          "function later(x:number):Promise<number>{return Promise.resolve(x);}"
          "async function nested(x:number):Promise<number>{return later(x);}"
          "async function finish():Promise<void>{await task.yield();}"
          "let p:Promise<number>=nested(20).then(x=>x+1);"
          "let pair:[number,string]=await Promise.all([p,Promise.resolve('ok')]);"
          "let status:string=pair[1]; answer=pair[0]*2;await finish();");
      if (rc) fprintf(stderr, "Typed async run failed: %s\n", toad_script_get_error(ctx));
      check_equal(rc, 0);
      check_equal(toad_script_get_num(ctx, "answer"), 42.0);
      check_equal(toad_script_get_str(ctx, "status"), "ok");
      const char *invalid[] = {
          "async function bad():number { return 42; }",
          "function bad():Promise<number> { return 42; }",
          "async function bad():Promise<number> { return Promise.resolve('x'); }",
          "async function bad():Promise<number> { return 'x'; }",
          "let bad:string=await Promise.resolve(42);",
          "let bad:Promise<string>=Promise.resolve(42);",
          "let bad:number=Promise.resolve(42);",
          "let bad:[number,string]=await Promise.all([Promise.resolve(3),4]);",
          "let bad:string=await Promise.resolve(3).then(n=>n+1);",
          "let bad=Promise.resolve(3).then((n:string)=>n);",
          "let bad=Promise.resolve(3).finally(n=>n);",
          "let bad=Promise.all(false);"
      };
      for (size_t i = 0; i < sizeof(invalid)/sizeof(invalid[0]); ++i) {
        int status = toad_script_compile_ast(ctx, invalid[i]);
        if (status != -1) fprintf(stderr, "Unexpected success for %s\n", invalid[i]);
        check_equal(status, -1);
        check_contains(toad_script_get_error(ctx), "Type error");
      }
      toad_script_free(ctx);
    }

    it("schedules async calls and awaits nested tasks in both AST entry points") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script =
          "async function inner(x) { await task.yield(); return map{value: x + 1}; }"
          "async function outer(x) { return await inner(x); }"
          "handle = outer(41);"
          "pending = task.active_count();"
          "answer = await handle;"
          "result = answer.value;"
          "settled = task.active_count();";

      check((toad_script_run(ctx_interp, script)) == (0));
      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(42.0)) <= (double)(EPS));
      check_equal(toad_script_get_num(ctx_interp, "pending"), 1.0);
      check_equal(toad_script_get_num(ctx_jit, "pending"), 1.0);
      check_equal(toad_script_get_num(ctx_interp, "settled"), 0.0);
      check_equal(toad_script_get_num(ctx_jit, "settled"), 0.0);

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("preserves ordinary maps through await") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "packet = map {status: \"suspended\", value: 41};"
                           "awaited = await packet;"
                           "result = awaited.value + 1;";

      check((toad_script_run(ctx_interp, script)) == (0));
      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(42.0)) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("delivers structured exceptions and consumes async handles once") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      check_not_null(ctx);
      const char *script =
          "async function fail() { throw map{code: 42}; }"
          "handle = fail();"
          "code = try { await handle; } catch (err) { err.code; };";
      check_equal(toad_script_run_jit(ctx, script), 0);
      check_equal(toad_script_get_num(ctx, "code"), 42.0);
      check_equal(toad_script_run_jit(ctx, "result = await handle;"), -1);
      check_contains(toad_script_get_error(ctx), "consumed");
      toad_script_free(ctx);
    }

    it("keeps first-class async functions and returned closures callable") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      check_not_null(ctx);
      check_equal(toad_script_run_jit(ctx,
          "make = async function(x = 40) { return y => x + y; };"
          "add = await make();"), 0);
      check_equal(toad_script_run(ctx, "answer = add(2);"), 0);
      check_equal(toad_script_get_num(ctx, "answer"), 42.0);
      toad_script_free(ctx);
    }

    it("keeps methods of a class created in an async body callable after await") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      check_not_null(ctx);
      check_equal(toad_script_run(ctx,
          "async function make_class(x) {"
          "  class Reply { static answer() { return x; } }"
          "  return Reply;"
          "}"
          "ReplyType = await make_class(42);"), 0);
      check_equal(toad_script_run_jit(ctx, "answer = ReplyType.answer();"), 0);
      check_equal(toad_script_get_num(ctx, "answer"), 42.0);
      toad_script_free(ctx);
    }

    it("fails exhausted async admission and frees capacity after cancellation and await") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      check_not_null(ctx);
      check_equal(toad_script_set_task_capacity(ctx, 1), 0);
      check_equal(toad_script_run(ctx,
          "async function value(delay) { if (delay) { await task.sleep(delay); } return 42; }"
          "first = value(10000);"
          "second = value(0);"), -1);
      check_contains(toad_script_get_error(ctx), "capacity exhausted");
      check_equal(toad_script_run(ctx,
          "cancelled = task.cancel(first);"
          "observed = \"\";"
          "try { await first; } catch (err) { observed = err; }"
          "answer = await value(0);"), 0);
      check_equal(toad_script_get_num(ctx, "cancelled"), 1.0);
      check_equal(toad_script_get_str(ctx, "observed"), "task was cancelled");
      check_equal(toad_script_get_num(ctx, "answer"), 42.0);
      toad_script_free(ctx);
    }

    it("runs scalar async functions and async generators with await and try/finally on Micro-VM") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      check_not_null(ctx);
      check_equal(toad_script_run(ctx,
          "let fin = 0;"
          "async function sum_loop(n: number): Promise<number> {"
          "  let acc = 0;"
          "  for (let i = 0; i < n; i++) {"
          "    acc += await Promise.resolve(i);"
          "  }"
          "  return acc;"
          "}"
          "async function try_async(fail: number): Promise<number> {"
          "  let out = 0;"
          "  try {"
          "    await task.yield();"
          "    if (fail) { await Promise.reject('boom'); }"
          "    return 40;"
          "  } catch {"
          "    out = 10;"
          "  } finally {"
          "    await task.yield();"
          "    fin += 1;"
          "  }"
          "  return out + 2;"
          "}"
          "async function* gen_try(): AsyncGenerator<number> {"
          "  try {"
          "    for (let i = 0; i < 5; i++) {"
          "      await task.yield();"
          "      yield i * 10;"
          "    }"
          "  } finally {"
          "    fin += 100;"
          "  }"
          "}"
          "let r_sum = await sum_loop(16);"
          "let r_ok = await try_async(0);"
          "let r_err = await try_async(1);"
          "let r_gen = 0;"
          "for await (const v of gen_try()) {"
          "  r_gen += v;"
          "  if (v == 20) break;"
          "}"), 0);
      check_equal(toad_script_get_num(ctx, "r_sum"), 120.0);
      check_equal(toad_script_get_num(ctx, "r_ok"), 40.0);
      check_equal(toad_script_get_num(ctx, "r_err"), 12.0);
      check_equal(toad_script_get_num(ctx, "r_gen"), 30.0);
      check_equal(toad_script_get_num(ctx, "fin"), 102.0);
      toad_script_free(ctx);
    }
  }

  describe("nullish coalescing") {
    it("should preserve values, short-circuit the RHS, and match the interpreter") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script =
          "hits = 0;"
          "result = 10 ?? (hits = 1);"
          "zero = 0 ?? 42;"
          "fallback = null ?? 7;";

      check((toad_script_run(ctx_interp, script)) == (0));
      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_interp, "result")) - (double)(10.0)) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(10.0)) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_interp, "hits")) - (double)(0.0)) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "hits")) - (double)(0.0)) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "zero")) - (double)(0.0)) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "fallback")) - (double)(7.0)) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }
  }
}
