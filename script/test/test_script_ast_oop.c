#include "../src/internal.h"
#include "tinytest.h"
#include <toad/script.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

#define EPS 1e-9

spec("toad_script_ast_oop") {
  describe("Class fields and parameter properties") {
    it("initializes properties after super and binds defaults, patterns and rest parameters") {
      toad_script_ctx_t *ctx=toad_script_init(TOAD_SCRIPT_INIT_BARE);
      check_not_null(ctx);
      check_equal(toad_script_run(ctx,
          "class Base{constructor(protected base:number){}read(){return this.base;}}"
          "class Child extends Base{"
          "constructor(public start:number,private fee:number=2){super(start-1);this.start++;}"
          "total({n=0}:{n?:number}={},...rest:number[]):number{"
          "return this.read()+this.start+this.fee+n+rest.reduce((s,x)=>s+x,0);}}"
          "let child=new Child(20);answer=child.total();extra=child.total({n:1},2,3);"
          "errors=0;try{child.fee=0;}catch{errors++;}"
          "try{let v=child.base;}catch{errors++;}"
          "try{new Child('wrong');}catch{errors++;}"),0);
      check_equal(toad_script_get_num(ctx,"answer"),42.0);
      check_equal(toad_script_get_num(ctx,"extra"),48.0);
      check_equal(toad_script_get_num(ctx,"errors"),3.0);
      toad_script_free(ctx);
    }

    it("preserves readonly and compound contracts on instances after the defining AST is released") {
      toad_script_ctx_t *ctx=toad_script_init(TOAD_SCRIPT_INIT_BARE);
      check_not_null(ctx);
      check_equal(toad_script_run(ctx,
          "class Row{static readonly unit='kg';readonly id:number;"
          "readonly info:{count:number}={count:0};"
          "constructor(public readonly name:string,public nums:readonly number[],id:number){this.id=id;}"
          "edit(){this.id++;}}class Child extends Row{}"
          "let row=new Child('Ada',[20],21);let alias=row;"),0);
      check_equal(toad_script_run(ctx,
          "errors=0;try{row.id=0;}catch{errors++;}try{alias.name='bad';}catch{errors++;}"
          "try{row.edit();}catch{errors++;}try{Child.unit='bad';}catch{errors++;}"
          "try{row.info={count:0};}catch{errors++;}try{row.nums[0]=0;}catch{errors++;}"
          "try{alias.nums=['wrong'];}catch{errors++;}row.info.count++;"
          "answer=row.nums[0]+row.info.count+row.id;name=row.name;unit=Row.unit;"),0);
      check_equal(toad_script_get_num(ctx,"errors"),7.0);
      check_equal(toad_script_get_num(ctx,"answer"),42.0);
      check_equal(toad_script_get_str(ctx,"name"),"Ada");
      check_equal(toad_script_get_str(ctx,"unit"),"kg");
      toad_script_free(ctx);
    }

    it("rejects duplicate properties and bad field initializers before publishing the class") {
      toad_script_ctx_t *ctx=toad_script_init(TOAD_SCRIPT_INIT_BARE);
      check_not_null(ctx);
      check_equal(toad_script_compile_ast(ctx,"class C{x:number;constructor(public x:number){}}"),-1);
      check_equal(toad_script_compile_ast(ctx,"class C{constructor(private public x){}}"),-1);
      check_equal(toad_script_compile_ast(ctx,"class C{method(private x){}}"),-1);
      check_equal(toad_script_compile_ast(ctx,"class C{constructor(public ...args){}}"),-1);
      check_equal(toad_script_compile_ast(ctx,"class C{readonly f(){}}"),-1);
      check_equal(toad_script_compile_ast(ctx,"class C{x:number='bad';}"),-1);
      check_equal(toad_script_run(ctx,"function input(){return 'wrong';}"),0);
      check_equal(toad_script_run(ctx,"class Broken{qty:number=input();}"),-1);
      check_not_null(strstr(toad_script_get_error(ctx),"qty"));
      check_equal(toad_script_run(ctx,
          "class Ints{data:int64[]=[1,2];}let holder={v:new Ints()};"
          "holder.v.data=[20,22];answer=holder.v.data[0]+holder.v.data[1];"
          "exact=is_int64(holder.v.data[1]);"),0);
      check_equal(toad_script_get_num(ctx,"answer"),42.0);
      check_equal(toad_script_get_num(ctx,"exact"),1.0);
      toad_script_free(ctx);
    }
  }

  describe("Generic classes and methods") {
    it("retains generic callable contracts through fields, arguments, and source replacement") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_BARE);
      check_not_null(ctx);
      check_equal(toad_script_run(ctx,
          "type Identity=<T>(x:T)=>T;"
          "type Ops={id<T>(x:T):T;add(x:number):number};"
          "function call(op:Identity):number{return op<number>(42);}"
          "let fn:Identity=<U>(x:U):U=>x;"
          "let ops:Ops={id<V>(x:V):V{return x;},add(x:number):number{return x+2;}};"
          "let plain={id<Z>(x:Z):Z{return x;}};"
          "a=call(fn);b=ops.add(ops.id(40));"), 0);
      check_equal(toad_script_run(ctx,
          "let value:number=ops.id<number>(42);let name:string=fn('ok');"
          "c=value;d=plain.id<number>(42);label=name;"), 0);
      check_equal(toad_script_get_num(ctx, "a"), 42.0);
      check_equal(toad_script_get_num(ctx, "b"), 42.0);
      check_equal(toad_script_get_num(ctx, "c"), 42.0);
      check_equal(toad_script_get_num(ctx, "d"), 42.0);
      check_equal(toad_script_get_str(ctx, "label"), "ok");
      check_equal(toad_script_run(ctx, "let wrong:string=ops.id(42);"), -1);
      check_contains(toad_script_get_error(ctx), "string");
      toad_script_free(ctx);
    }

    it("binds generic method parameters by position and validates returned dynamic values") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_BARE);
      check_not_null(ctx);
      check_equal(toad_script_run(ctx,
          "interface Api<T>{map<U>(x:T,fn:(s:T)=>U):U;pair<A,B>(x:A,y:B):[A,B];}"
          "let api:Api<number>={map<V>(x:number,fn:(y:number)=>V):V{return fn(x);},"
          "pair<X,Y>(x:X,y:Y):[X,Y]{return [x,y];}};"
          "label=api.map<string>(42,(x:number):string=>`n${x}`);"
          "let r=api.pair('x',42);answer=r[1];"
          "interface Default{take<T=number>():T;}"
          "let d:Default={take<U=string>():U{let n:any=42;return n;}};"
          "first=d.take();"
          "interface Shadow<T>{value:T;id<T>(x:T):T;}"
          "let s:Shadow<string>={value:'ok',id<U>(x:U):U{return x;}};other=s.id(42);"
          "let obj:{id<T>(x:T):T}={id<U>(x:U):U{let bad:any='bad';return bad;}};"
          "let rec:{id<T>(x:T):T}={id:<V>(x:V):V=>{let bad:any='bad';return bad;}};"
          "errors=0;try{obj.id(42);}catch{errors++;}try{rec.id(42);}catch{errors++;}"), 0);
      check_equal(toad_script_run(ctx,
          "second=d.take();try{obj.id(42);}catch{errors++;}try{rec.id(42);}catch{errors++;}"), 0);
      check_equal(toad_script_get_num(ctx, "answer"), 42.0);
      check_equal(toad_script_get_num(ctx, "first"), 42.0);
      check_equal(toad_script_get_num(ctx, "second"), 42.0);
      check_equal(toad_script_get_num(ctx, "other"), 42.0);
      check_equal(toad_script_get_num(ctx, "errors"), 4.0);
      check_equal(toad_script_get_str(ctx, "label"), "n42");
      toad_script_free(ctx);
    }

    it("specializes generic interface methods and abstract overrides without sharing local names") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_BARE);
      check_not_null(ctx);
      check_equal(toad_script_run(ctx,
          "type Row={amount:number;tag:string};"
          "interface Api<T>{get<K extends keyof T>(x:T,k:K):T[K];}"
          "class Store<T> implements Api<T>{get<U extends keyof T>(x:T,k:U):T[U]{return x[k];}}"
          "let api:Api<Row>=new Store<Row>();let row:Row={amount:42,tag:'ok'};"
          "let n:number=api.get(row,'amount');let tag:string=api.get(row,'tag');"
          "abstract class Parent<T>{abstract pick<U>(v:T,k:U):U;run(v:T){return this.pick<number>(v,42);}}"
          "class Child<S> extends Parent<S>{pick<R>(v:S,k:R):R{return k;}}"
          "let o:Parent<string>=new Child<string>();"
          "let p:number=o.pick('ok',42);answer=n+p+o.run('ok');label=tag;"), 0);
      check_equal(toad_script_get_num(ctx, "answer"), 126.0);
      check_equal(toad_script_get_str(ctx, "label"), "ok");
      toad_script_free(ctx);
    }

    it("rejects narrowing a generic method or substituting an unrelated result") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_BARE);
      check_not_null(ctx);
      const char *bad[] = {
          "interface I{id<T>(x:T):T;}let a:I={id<U>(x:U):string{return 'bad';}};",
          "interface I{id<T>(x:T):T;}let a:I={id<U extends number>(x:U):U{return x;}};",
          "interface I{id<T extends number>(x:T):T;}let a:I={id<U>(x:U):U{return x;}};a.id('bad');",
          "interface I{get<T>(x:T):Missing;}",
          "type Id=<T>(x:T)=>T;let f:Id=<U>(x:U):U=>x;let v:string=f(42);",
          "type Id=<T extends number=string>(x:T)=>T;",
          "type Id=<T>(x:T)=>T;let f:Id=(x:number):number=>x;",
          "abstract class A{abstract id<T>(x:T):T;}class B extends A{id<U>(x:U):string{return 'bad';}}",
          "abstract class A{abstract id<T>(x:T):T;}class B extends A{id(x:number):number{return x;}}",
          "abstract class A{abstract id<T>(x:T):T;}class B extends A{id<U extends number>(x:U):U{return x;}}",
      };
      for (size_t i = 0; i < sizeof(bad) / sizeof(*bad); ++i) {
        check_equal(toad_script_compile_ast(ctx, bad[i]), -1);
        check_contains(toad_script_get_error(ctx), "Type error");
      }
      toad_script_free(ctx);
    }

    it("infers distinct instances and resolves factories declared before their classes") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_BARE);
      check_not_null(ctx);
      check_equal(toad_script_run(ctx,
          "function make():Box<number>{return Factory.wrap<number>(40);}"
          "class Factory{static wrap<T>(x:T):Box<T>{return new Box<T>(x);}}"
          "class Box<T>{constructor(public value:T){}read():T{return this.value;}"
          "copy():Box<T>{return new Box<T>(this.value);}id<T>(x:T):T{return x;}}"
          "let a:Box<number>=make();let b:Box<string>=new Box('ok');"
          "let c:Box<number>=a.copy();c.value+=2;let read:()=>number=c.read;"
          "answer=read();start=a.value;label=a.id<string>(b.read());"
          "let pair=new Box<Box<number>>(Box<number>(42));nested=pair.value.read();"), 0);
      check_equal(toad_script_get_num(ctx, "answer"), 42.0);
      check_equal(toad_script_get_num(ctx, "nested"), 42.0);
      check_equal(toad_script_get_num(ctx, "start"), 40.0);
      check_equal(toad_script_get_str(ctx, "label"), "ok");
      toad_script_free(ctx);
    }

    it("specializes public methods and accessors without invoking them during shape checks") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_BARE);
      check_not_null(ctx);
      check_equal(toad_script_run(ctx,
          "reads=0;interface Cell<T>{value:T;read():T;put(n:T):void;}"
          "class Slot<T> implements Cell<T>{constructor(private v:T){}"
          "get value():T{reads++;return this.v;}set value(n:T){this.v=n;}"
          "read():T{return this.v;}put(n:T):void{this.v=n;}}"
          "let row:Cell<number>=new Slot<number>(40);before=reads;row.put(row.value+2);"
          "answer=row.read();let other:any=row;errors=0;"
          "try{other.value='x';}catch{errors++;}try{other.put('x');}catch{errors++;}"
          "try{let bad:Cell<string>=other;}catch{errors++;}after=other.read();"
          "interface List<T>{all():T[];replace(items:T[]):void;}"
          "class Items<T> implements List<T>{constructor(public items:T[]){}"
          "all():T[]{return this.items;}replace(items:T[]){this.items=items;}}"
          "let items:List<int64>=new Items<int64>([40]);items.replace([42]);"
          "exact=is_int64(items.all()[0]);"), 0);
      check_equal(toad_script_get_num(ctx, "before"), 0.0);
      check_equal(toad_script_get_num(ctx, "reads"), 1.0);
      check_equal(toad_script_get_num(ctx, "errors"), 3.0);
      check_equal(toad_script_get_num(ctx, "answer"), 42.0);
      check_equal(toad_script_get_num(ctx, "after"), 42.0);
      check_equal(toad_script_get_num(ctx, "exact"), 1.0);
      toad_script_free(ctx);
    }

    it("binds dependent constraints and validates runtime inputs before executing user code") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_BARE);
      check_not_null(ctx);
      check_equal(toad_script_run(ctx,
          "calls=0;errors=0;function wrong():any{return 'bad';}"
          "class Pair<T,U extends T>{constructor(public a:T,public b:U){calls++;}"
          "check<V extends T>(v:V):V{calls++;return v;}}"
          "let p:Pair<number,int64>=new Pair<number,int64>(40,2);"
          "let q=new Pair(40,2);answer=p.a+p.check<number>(q.b);"
          "try{new Pair<number,int64>(40,wrong());}catch{errors++;}"
          "try{p.check<int64>(wrong());}catch{errors++;}"
          "class Default<T>{x:T=wrong();constructor(){calls++;}}"
          "try{new Default<number>();}catch{errors++;}"
          "class Bucket<T>{constructor(public items:T[]){}first():T{return this.items[0];}}"
          "let b:any=new Bucket<int64>([42]);"
          "try{b.items[0]='x';}catch{errors++;}try{b.items.push(true);}catch{errors++;}"
          "exact=is_int64(b.first());after=b.first();"), 0);
      check_equal(toad_script_get_num(ctx, "answer"), 42.0);
      check_equal(toad_script_get_num(ctx, "after"), 42.0);
      check_equal(toad_script_get_num(ctx, "exact"), 1.0);
      check_equal(toad_script_get_num(ctx, "calls"), 3.0);
      check_equal(toad_script_get_num(ctx, "errors"), 5.0);
      toad_script_free(ctx);
    }

    it("retains concrete contracts in objects, closures and suspended generators across programs") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_BARE);
      check_not_null(ctx);
      check_equal(toad_script_run(ctx,
          "class Box<T>{constructor(public value:T){}read():T{return this.value;}"
          "put(value:T){this.value=value;}}"
          "function make<T>(x:T){return ()=>new Box<T>(x);}"
          "function* emit<T>(x:T):Generator<Box<T>>{yield new Box<T>(x);}"
          "let build=make<number>(42);let it=emit<string>('ok');"
          "let previous=new Box<number>(40);let saved=previous.read;"), 0);
      check_equal(toad_script_run(ctx,
          "let old:Box<number>=build();let yielded:Box<string>=it.next().value;"
          "let fresh:Box<string>=new Box<string>('hi');errors=0;"
          "try{previous.put('bad');}catch{errors++;}"
          "let dynamic:any=yielded;try{let mismatch:Box<number>=dynamic;}catch{errors++;}"
          "answer=old.read();start=saved();label=yielded.read()+fresh.read();"), 0);
      check_equal(toad_script_get_num(ctx, "answer"), 42.0);
      check_equal(toad_script_get_num(ctx, "start"), 40.0);
      check_equal(toad_script_get_str(ctx, "label"), "okhi");
      check_equal(toad_script_get_num(ctx, "errors"), 2.0);
      toad_script_free(ctx);
    }

    it("projects base arguments across inherited constructors, super calls and interfaces") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_BARE);
      check_not_null(ctx);
      check_equal(toad_script_run(ctx,
          "interface Source<T>{read():T;}"
          "class Box<T>{constructor(public value:T){}read():T{return this.value;}"
          "put(x:T){this.value=x;}}"
          "class Rows<U> extends Box<U[]>{first():U{return this.value[0];}}"
          "class Totals extends Rows<int64> implements Source<int64[]>{}"
          "let data=new Totals([42]);let src:Source<int64[]>=data;"
          "let base:Box<int64[]>=data;let dyn:any=data;errors=0;"
          "try{dyn.put(['bad']);}catch{errors++;}try{dyn.value[0]=true;}catch{errors++;}"
          "answer=src.read()[0];exact=is_int64(data.first());size=base.value.length;"
          "class Pair<A,B>{constructor(public a:A,public b:B){}read():B{return this.b;}}"
          "class Flip<B,A> extends Pair<A,B>{constructor(v:B,k:A){super(k,v);}"
          "override read():B{return super.read();}}"
          "let pair:Pair<string,number>=new Flip(42,'key');"
          "flipped=pair.read();label=pair.a;"), 0);
      check_equal(toad_script_get_num(ctx, "answer"), 42.0);
      check_equal(toad_script_get_num(ctx, "size"), 1.0);
      check_equal(toad_script_get_num(ctx, "exact"), 1.0);
      check_equal(toad_script_get_num(ctx, "errors"), 2.0);
      check_equal(toad_script_get_num(ctx, "flipped"), 42.0);
      check_equal(toad_script_get_str(ctx, "label"), "key");
      check_equal(toad_script_run(ctx,
          "let more:Box<int64[]>=new Totals([40,2]);later=more.read()[0]+more.value[1];"), 0);
      check_equal(toad_script_get_num(ctx, "later"), 42.0);
      toad_script_free(ctx);
    }

    it("keeps generic signatures on class aliases, bound methods and retained functions") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_BARE);
      check_not_null(ctx);
      check_equal(toad_script_run(ctx,
          "class Box<T>{constructor(public value:T){}"
          "id<U extends T>(x:U):U{return x;}static wrap<U>(x:U):Box<U>{return new Box<U>(x);}"
          "read():T{return this.value;}read(x:number):number{return x;}"
          "read(x:string):string{return x;}}"
          "function wrap<T>(x:T):Box<T>{return new Box<T>(x);}"
          "const Alias=Box;let a:Box<number>=new Alias<number>(40);"
          "let b=Alias.wrap<number>(2);let save=a.id;let fn=wrap;"
          "total=a.read()+save<number>(b.read());label=a.read('ok');"
          "numericRead=a.read(42);let c:Box<number>=fn(42);"), 0);
      check_equal(toad_script_get_num(ctx, "total"), 42.0);
      check_equal(toad_script_get_num(ctx, "numericRead"), 42.0);
      check_equal(toad_script_get_str(ctx, "label"), "ok");
      check_equal(toad_script_run(ctx,
          "let d:Box<number>=wrap<number>(40);let extra=save<number>(2);"
          "let result=fn<string>('text');later=a.id<number>(d.read())+extra;"
          "stored=result.read();"), 0);
      check_equal(toad_script_get_num(ctx, "later"), 42.0);
      check_equal(toad_script_get_str(ctx, "stored"), "text");
      check_equal(toad_script_compile_ast(ctx, "save<string>('bad');"), -1);
      check_not_null(strstr(toad_script_get_error(ctx), "Generic constraint"));
      check_equal(toad_script_compile_ast(ctx, "wrap<string>(42);"), -1);
      check_not_null(strstr(toad_script_get_error(ctx), "expects 'string'"));
      toad_script_free(ctx);
    }

    it("applies dependent class and method defaults before and after script replacement") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_BARE);
      check_not_null(ctx);
      check_equal(toad_script_run(ctx,
          "class Base<T=number,U=T[]>{constructor(public values:U){}"
          "read<R=T>(x:any):R{return x;}}"
          "class Totals extends Base{}class Words extends Base<string>{}"
          "let totals:Base=new Totals([40,2]);let words:Base<string>=new Words(['ok']);"
          "let save=totals.read;answer=save(totals.values[0])+totals.read(2);"
          "let text=words.read('ok');"
          "class Box<T=number>{constructor(public item:T){}}"
          "let inferred:Box<string>=new Box('ok');"
          "class Shape<T extends number=number,U extends T=T>{read(x:U):T{return x;}}"
          "let shape:Shape=new Shape();let id=shape.read(42);"), 0);
      check_equal(toad_script_get_num(ctx, "answer"), 42.0);
      check_equal(toad_script_run(ctx,
          "let other:Base=new Totals([42]);again=save(other.values[0]);"
          "errors=0;try{save('bad');}catch{errors++;}try{words.values[0]=1;}catch{errors++;}"
          "try{totals.values.push('bad');}catch{errors++;}result=words.values[0];"), 0);
      check_equal(toad_script_get_num(ctx, "errors"), 3.0);
      check_equal(toad_script_get_num(ctx, "again"), 42.0);
      check_equal(toad_script_get_str(ctx, "result"), "ok");
      check_equal(toad_script_compile_ast(ctx, "new Totals(['bad']);"), -1);
      check_not_null(strstr(toad_script_get_error(ctx), "number"));
      toad_script_free(ctx);
    }

    it("rejects invalid substitutions, constraints and static references during validation") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_BARE);
      check_not_null(ctx);
      const char *bad[] = {
          "class Box<T>{constructor(public x:T){}}new Box<number>('x');",
          "class Box<T>{constructor(public x:T){}}let b=new Box(42);b.x='x';",
          "class Box<T>{constructor(public x:T){}}let b:Box<string>=new Box<number>(42);",
          "class Box<T>{constructor(public x:T){}}let b:Box=new Box<number>(42);",
          "class Box<T>{constructor(public x:T){}}new Box<number,string>(42);",
          "class Box<T>{}new Box();",
          "class Box<T extends number=string>{}",
          "class Base<T=number>{constructor(public x:T){}}class C extends Base{}new C('bad');",
          "class Box<T=number>{read(x:T):T{return x;}}new Box().read('bad');",
          "class Pair<T=number,U extends T=T>{constructor(public x:U){}}new Pair('bad');",
          "class Pair<T,U=T>{constructor(public x:T,public y:U){}}new Pair<string>('ok',42);",
          "class Box<T extends number>{}new Box<string>();",
          "class Pair<T,U extends T>{}new Pair<number,string>();",
          "class Pair<T,U extends T>{constructor(public x:T,public y:U){}}new Pair(42,'x');",
          "class Box<T>{static field:T;}",
          "class Box<T>{static f(t:T):T{return t;}}",
          "class Box<T>{constructor(public x:T){}put<U>(v:U){this.x=v;}}",
          "class C{wrap<U extends number>(x:U):U{return x;}}new C().wrap<string>('x');",
          "class C{wrap<U>(x:U):U{return x;}}let n:string=new C().wrap(42);",
          "class Box<T>{}class Plain extends Box{}",
          "class Base<T extends number>{}class Invalid extends Base<string>{}",
          "class Base<T>{constructor(public x:T){}}class N extends Base<number>{}new N('bad');",
          "class B<T>{constructor(public x:T){}}class N extends B<number>{}let b:B<string>=new N(1);",
          "class B<T>{constructor(public x:T){}}class N extends B<number>{}let b=new N(1);b.x='x';",
          "class Plain{}new Plain<number>();",
      };
      for (size_t i = 0; i < sizeof(bad) / sizeof(*bad); ++i) {
        check_equal(toad_script_compile_ast(ctx, bad[i]), -1);
        check_not_null(strstr(toad_script_get_error(ctx), "Type error"));
      }
      toad_script_free(ctx);
    }

    it("bounds retained storage when reusing a plan with generic factories and rejected writes") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_BARE);
      check_not_null(ctx);
      toad_script_compiled_t *plan = toad_script_compile(ctx,
          "class Cell<T>{constructor(public value:T){}read():T{return this.value;}}"
          "function factory<T>(x:T){return ()=>new Cell<T>(x);}"
          "let make=factory<number>(42);let c:any=make();"
          "try{c.value='bad';}catch{errors++;}answer=c.read();");
      check_not_null(plan);
      toad_script_bind_num(ctx, "errors", 0);
      toad_script_memory_stats_t warm, end;
      for (int i = 0; i < 16; ++i) check_equal(toad_script_exec(ctx, plan), 0);
      check_equal(toad_script_get_memory_stats(ctx, &warm), 0);
      for (int i = 0; i < 1024; ++i) check_equal(toad_script_exec(ctx, plan), 0);
      check_equal(toad_script_get_memory_stats(ctx, &end), 0);
      check_equal(toad_script_get_num(ctx, "answer"), 42.0);
      check_equal(toad_script_get_num(ctx, "errors"), 1040.0);
      check_equal(end.context_bytes, warm.context_bytes);
      toad_script_compiled_free(plan);
      toad_script_free(ctx);
    }
  }

  describe("Class and interface accessors") {
    it("reads a selected property once and skips both getter and RHS when appropriate") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_BARE);
      check_not_null(ctx);
      check_equal(toad_script_run(ctx,
          "class Counter{private n=0;reads=0;writes=0;"
          "get value():number{this.reads++;return this.n;}"
          "set value(n){this.writes++;this.n=n;}peek(){return this.n;}}"
          "let box=new Counter();"), 0);
      check_equal(toad_script_run(ctx,
          "effects=0;box.value=39;before=box.reads;first=box['value']++;next=++box.value;"
          "box.value+=1;box.value?" "?=(effects++);answer=box.peek();"
          "reads=box.reads;writes=box.writes;"), 0);
      check_equal(toad_script_get_num(ctx, "before"), 0.0);
      check_equal(toad_script_get_num(ctx, "first"), 39.0);
      check_equal(toad_script_get_num(ctx, "next"), 41.0);
      check_equal(toad_script_get_num(ctx, "answer"), 42.0);
      check_equal(toad_script_get_num(ctx, "reads"), 4.0);
      check_equal(toad_script_get_num(ctx, "writes"), 4.0);
      check_equal(toad_script_get_num(ctx, "effects"), 0.0);
      toad_script_free(ctx);
    }

    it("supports inherited, abstract, static and callable properties before argument evaluation") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_BARE);
      check_not_null(ctx);
      check_equal(toad_script_run(ctx,
          "order=0;function arg(){order=order*10+2;return 40;}"
          "abstract class Abstract{abstract get result():number;}"
          "class Base extends Abstract{n=null;get x(){return this.n;}set x(v){this.n=v;}"
          "static n=40;static get x(){return Base.n;}static set x(v){Base.n=v;}"
          "get fn(){order=order*10+1;return n=>n+2;}static get inc(){return n=>n+2;}"
          "override get result():number{return this.n;}}"
          "class Child extends Base{override get x(){return super.x+2;}"
          "override set x(v){super.x=v;}get(){return super.fn(arg());}set(n){this.x=n;}"
          "update(){super.x?" "?=39;let old=super.x++;++super.x;super.x+=1;super.x||=0;return old;}"
          "static update(){super.x+=2;return super.inc(40);}}"
          "let item=new Child();old=item.update();updated=item.result;item.set(40);"
          "viaSuper=item.x;viaFn=item.get();direct=item.fn(arg());stat=Child.update();staticValue=Child.x;"), 0);
      check_equal(toad_script_get_num(ctx, "old"), 39.0);
      check_equal(toad_script_get_num(ctx, "updated"), 42.0);
      check_equal(toad_script_get_num(ctx, "viaSuper"), 42.0);
      check_equal(toad_script_get_num(ctx, "viaFn"), 42.0);
      check_equal(toad_script_get_num(ctx, "direct"), 42.0);
      check_equal(toad_script_get_num(ctx, "order"), 1212.0);
      check_equal(toad_script_get_num(ctx, "stat"), 42.0);
      check_equal(toad_script_get_num(ctx, "staticValue"), 42.0);
      toad_script_free(ctx);
    }

    it("checks structural properties without executing getters until the actual read") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_BARE);
      check_not_null(ctx);
      check_equal(toad_script_run(ctx,
          "interface Slot<T>{get value():T;set value(v:T);}"
          "interface Source{readonly value:number;}"
          "interface Sink{set value(v:number);}"
          "class Box implements Slot<number>{n=40;reads=0;"
          "get value():number{this.reads++;return this.n;}set value(v){this.n=v;}}"
          "class Stored implements Slot<number>{value:number=42;}"
          "class Writer implements Sink{n=0;set value(n:number){this.n=n;}}"
          "let b=new Box();let slot:Slot<number>=b;let src:Source=b;before=b.reads;"
          "slot.value+=2;answer=src.value;reads=b.reads;stored=new Stored().value;"
          "let writer=new Writer();let dst:Sink=writer;dst.value=42;written=writer.n;"), 0);
      check_equal(toad_script_get_num(ctx, "before"), 0.0);
      check_equal(toad_script_get_num(ctx, "answer"), 42.0);
      check_equal(toad_script_get_num(ctx, "reads"), 2.0);
      check_equal(toad_script_get_num(ctx, "stored"), 42.0);
      check_equal(toad_script_get_num(ctx, "written"), 42.0);
      check_equal(toad_script_run(ctx,
          "interface Read{get n():number;}class Bad implements Read{get n(){return 'x';}}"
          "let bad:Read=new Bad();answer=bad.n;"), -1);
      check_not_null(strstr(toad_script_get_error(ctx), "number"));
      check_equal(toad_script_run(ctx,
          "interface ReadOnly{readonly n:number;}class Unchecked{get n(){return 'x';}}"
          "let unchecked:ReadOnly=new Unchecked();answer=unchecked['n'];"), -1);
      check_not_null(strstr(toad_script_get_error(ctx), "number"));
      toad_script_free(ctx);
    }

    it("preserves property snapshots during nested updates and rejects replaced receivers") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_BARE);
      check_not_null(ctx);
      check_equal(toad_script_run(ctx,
          "class Data{v={n:40};reads=0;writes=0;get data(){this.reads++;return this.v;}"
          "set data(v){this.writes++;this.v=v;}}"
          "let obj=new Data();obj.data.n+=2;answer=obj.v.n;reads=obj.reads;writes=obj.writes;"
          "let holder;class Rebind{n=40;get x(){holder=null;return this.n;}set x(v){this.n=v;}}"
          "holder={row:new Rebind()};let old=holder.row;errors=0;"
          "try{holder.row.x+=2;}catch{errors++;}retained=old.n;"
          "let root;class Direct{get x(){root=null;return 42;}}root=new Direct();value=root.x;"), 0);
      check_equal(toad_script_get_num(ctx, "answer"), 42.0);
      check_equal(toad_script_get_num(ctx, "reads"), 1.0);
      check_equal(toad_script_get_num(ctx, "writes"), 1.0);
      check_equal(toad_script_get_num(ctx, "errors"), 1.0);
      check_equal(toad_script_get_num(ctx, "retained"), 40.0);
      check_equal(toad_script_get_num(ctx, "value"), 42.0);
      toad_script_free(ctx);
    }

    it("propagates access, type and user errors without publishing failed writes") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_BARE);
      check_not_null(ctx);
      check_equal(toad_script_run(ctx,
          "class Guard{n=40;get value():number{return this.n;}"
          "set value(v){if(v<0){throw 'negative';}this.n=v;}"
          "get ro(){return this.n;}set wo(v){this.n=v;}private set hidden(v){this.n=v;}"
          "get fail(){throw 'getter';}}"
          "let guard=new Guard();errors=0;try{guard.ro=0;}catch{errors++;}"
          "try{let val=guard.wo;}catch{errors++;}try{guard.hidden=0;}catch{errors++;}"
          "try{guard.value=-1;}catch{errors++;}try{guard.value='x';}catch{errors++;}"
          "try{let val=guard.fail;}catch{errors++;}try{guard['get:ro']();}catch{errors++;}"
          "try{guard.value();}catch{errors++;}guard.value+=2;answer=guard.value;"), 0);
      check_equal(toad_script_get_num(ctx, "errors"), 8.0);
      check_equal(toad_script_get_num(ctx, "answer"), 42.0);
      toad_script_free(ctx);
    }

    it("initializes dependent fields in order for each instance and stops before a failed constructor") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_BARE);
      check_not_null(ctx);
      check_equal(toad_script_run(ctx,
          "class Base{n=32;get start(){return this.n;}a=this.start+1;b=this.a+1;"
          "c=this.b+1;d=this.c+1;}"
          "class Child extends Base{f=this.d+1;g=this.f+1;h=this.g+1;i=this.h+1;"
          "j=this.i+1;k:number=this.j+1;data:int64[]=[super.start,this.k];}"
          "let child=new Child();answer=child.k;exact=is_int64(child.data[1]);"
          "let counter=0;class Pair{get next(){return ++counter;}x=this.next;y=this.next;}"
          "let first=new Pair();let second=new Pair();"
          "order=first.x*1000+first.y*100+second.x*10+second.y;"
          "constructors=0;errors=0;class Invalid{get item(){return 'x';}"
          "x:number=this.item;constructor(){constructors++;}}"
          "class Throws{get item(){throw 'stop';}x=this.item;constructor(){constructors++;}}"
          "try{new Invalid();}catch{errors++;}try{new Throws();}catch{errors++;}"), 0);
      check_equal(toad_script_get_num(ctx, "answer"), 42.0);
      check_equal(toad_script_get_num(ctx, "exact"), 1.0);
      check_equal(toad_script_get_num(ctx, "order"), 1234.0);
      check_equal(toad_script_get_num(ctx, "constructors"), 0.0);
      check_equal(toad_script_get_num(ctx, "errors"), 2.0);
      toad_script_free(ctx);
    }

    it("retains a lexical receiver per arrow field and selects a callable before the arguments") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_BARE);
      check_not_null(ctx);
      check_equal(toad_script_run(ctx,
          "interface Transform{apply:(x:number)=>number;}"
          "class Base{add(n){return n+1;}}"
          "class Calc extends Base implements Transform{"
          "constructor(private amount:number){this.late=n=>this.amount+n;}"
          "apply=(n:number):number=>n+this.amount;get fn(){return n=>this.amount+n;}"
          "parent=n=>super.add(n)+1;static twice=x=>x*2;private hidden=x=>x;}"
          "let a:any=new Calc(2);let b=new Calc(3);let f=a.apply;let g=a.fn;"
          "let typed:Transform=b;let p=a.parent;let fromBody=a.late;"
          "function drop(){a=null;return 40;}first=a.apply(drop());"), 0);
      check_equal(toad_script_run(ctx,
          "other=typed.apply(39);escaped=f(40);late=fromBody(40);viaGetter=g(40);"
          "inherited=p(40);doubled=Calc.twice(21);blocked=0;"
          "try{b.hidden(1);}catch{blocked++;}"
          "function replace(){b.apply=n=>n-5;return 39;}"
          "original=b.apply(replace());replacement=b.apply(40);"), 0);
      const char *names[] = {"first", "other", "escaped", "late", "viaGetter",
                             "inherited", "doubled", "original"};
      for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); ++i)
        check_equal(toad_script_get_num(ctx, names[i]), 42.0);
      check_equal(toad_script_get_num(ctx, "blocked"), 1.0);
      check_equal(toad_script_get_num(ctx, "replacement"), 35.0);
      toad_script_free(ctx);
    }

    it("reclaims cycles between arrow fields and their instances after replacing a class") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_BARE);
      check_not_null(ctx);
      check_equal(toad_script_compile_ast(ctx,
          "class Item{private n=40;read=(x:number)=>this.n+x;}"
          "let item=new Item();let callback=item.read;answer=callback(2);"), 0);
      for (int i = 0; i < 16; ++i) check_equal(toad_script_exec_ast(ctx), 0);
      toad_script_memory_stats_t warm, end;
      check_equal(toad_script_get_memory_stats(ctx, &warm), 0);
      for (int i = 0; i < 512; ++i) check_equal(toad_script_exec_ast(ctx), 0);
      check_equal(toad_script_get_memory_stats(ctx, &end), 0);
      check_equal(end.context_bytes, warm.context_bytes);
      check_equal(toad_script_get_num(ctx, "answer"), 42.0);
      toad_script_free(ctx);
    }

    it("rejects conflicting definitions, malformed signatures and missing returns") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_BARE);
      check_not_null(ctx);
      const char *invalid[] = {
          "class C{get x(a){return a;}}", "class C{get x():void{}}",
          "class C{get x(){if(this.flag){return 1;}}}", "class C{get x(){return;}}",
          "class C{set x(){}}", "class C{set x(v,w){}}", "class C{set x(v=1){}}",
          "class C{set x(v?){}}", "class C{set x(...v){}}", "class C{set x(v){return 1;}}",
          "class C{get x():number{return 1;}set x(v:string){}}",
          "class C{x=0;get x(){return 1;}}", "class C{get x(){return 1;}x(){}}",
          "class C{get x(){return 1;}get x(){return 2;}}",
          "interface I{get x():string;set x(n:number);}"
      };
      for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i)
        check_equal(toad_script_compile_ast(ctx, invalid[i]), -1);
      check_equal(toad_script_run(ctx, "class A{get x(){return 1;}}class B extends A{x=1;}"), -1);
      check_not_null(strstr(toad_script_get_error(ctx), "conflict"));
      check_equal(toad_script_run(ctx, "class D{x=1;}class F extends D{get x(){return 2;}}"), -1);
      check_not_null(strstr(toad_script_get_error(ctx), "conflict"));
      toad_script_free(ctx);
    }
  }

  describe("user-defined functions") {

    it("should define and call a function") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      check((toad_script_run_jit(ctx, "function double(x) { return x * 2; } r = double(21);")) == (0));
      check(fabs((double)(toad_script_get_num(ctx, "r")) - (double)(42.0)) <= (double)(EPS));
      toad_script_free(ctx);
    }

    it("should compile more than 64 script functions into MIR") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      char script[8192];
      size_t len = 0;

      memset(script, 0, sizeof(script));
      for (int i = 0; i < 70; ++i) {
        len += (size_t)snprintf(script + len, sizeof(script) - len,
                                "function f%d(x) { return x + %d; } ", i, i);
      }
      len += (size_t)snprintf(script + len, sizeof(script) - len, "result = f69(1);");

      check((toad_script_compile_ast(ctx, script)) == (0));
      check((toad_script_exec_ast(ctx)) == (0));
      check(fabs((double)(toad_script_get_num(ctx, "result")) - (double)(70.0)) <= (double)(EPS));
      toad_script_free(ctx);
    }

    it("should specialize monomorphic higher-order function calls into MIR") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "function add1(x) { return x + 1; }"
                           "function apply(f, x) { return f(x); }"
                           "result = apply(add1, 41);";

      check((toad_script_compile_ast(ctx, script)) == (0));
      check((toad_script_exec_ast(ctx)) == (0));
      check(fabs((double)(toad_script_get_num(ctx, "result")) - (double)(42.0)) <= (double)(EPS));

      toad_script_free(ctx);
    }

    it("should specialize repeated flat monomorphic higher-order calls") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "function add1(x) { return x + 1; }"
                           "function both(f, x, y) { return f(x) + f(y); }"
                           "result = both(add1, 20, 20);";

      check((toad_script_compile_ast(ctx, script)) == (0));
      check((toad_script_exec_ast(ctx)) == (0));
      check(fabs((double)(toad_script_get_num(ctx, "result")) - (double)(42.0)) <= (double)(EPS));

      toad_script_free(ctx);
    }

    it("should specialize nested monomorphic higher-order calls") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "function add1(x) { return x + 1; }"
                           "function twice(f, x) { return f(f(x)); }"
                           "result = twice(add1, 40);";

      check((toad_script_compile_ast(ctx, script)) == (0));
      check((toad_script_exec_ast(ctx)) == (0));
      check(fabs((double)(toad_script_get_num(ctx, "result")) - (double)(42.0)) <= (double)(EPS));

      toad_script_free(ctx);
    }

    it("should specialize composed monomorphic higher-order calls") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "function inc(x) { return x + 1; }"
                           "function triple(x) { return x * 3; }"
                           "function compose(f, g, x) { return f(g(x)); }"
                           "result = compose(inc, triple, 13);";

      check((toad_script_compile_ast(ctx, script)) == (0));
      check((toad_script_exec_ast(ctx)) == (0));
      check(fabs((double)(toad_script_get_num(ctx, "result")) - (double)(40.0)) <= (double)(EPS));

      toad_script_free(ctx);
    }

    it("should specialize monomorphic higher-order calls with local temporaries") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "function add1(x) { return x + 1; }"
                           "function stage(f, x) { y = f(x); return f(y); }"
                           "result = stage(add1, 40);";

      check((toad_script_compile_ast(ctx, script)) == (0));
      check((toad_script_exec_ast(ctx)) == (0));
      check(fabs((double)(toad_script_get_num(ctx, "result")) - (double)(42.0)) <= (double)(EPS));

      toad_script_free(ctx);
    }

    it("should specialize inline monomorphic higher-order lambdas") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "function apply(f, x) { return f(x); }"
                           "result = apply(x => x + 1, 41);";

      check((toad_script_compile_ast(ctx, script)) == (0));
      check((toad_script_exec_ast(ctx)) == (0));
      check(fabs((double)(toad_script_get_num(ctx, "result")) - (double)(42.0)) <= (double)(EPS));

      toad_script_free(ctx);
    }

    it("should call native MIR functions that read outer variables") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "base = 40;"
                           "function addBase(x) { return base + x; }"
                           "result = addBase(2);";

      check((toad_script_run(ctx_interp, script)) == (0));
      check((toad_script_compile_ast(ctx_jit, script)) == (0));
      check((toad_script_exec_ast(ctx_jit)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(42.0)) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should specialize captured inline higher-order lambdas") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "function apply(f, x) { return f(x); }"
                           "base = 40;"
                           "result = apply(x => base + x, 2);";

      check((toad_script_run(ctx_interp, script)) == (0));
      check((toad_script_compile_ast(ctx_jit, script)) == (0));
      check((toad_script_exec_ast(ctx_jit)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(42.0)) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should specialize nested captured inline higher-order lambdas") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "function twice(f, x) { return f(f(x)); }"
                           "base = 1;"
                           "result = twice(x => base + x, 40);";

      check((toad_script_run(ctx_interp, script)) == (0));
      check((toad_script_compile_ast(ctx_jit, script)) == (0));
      check((toad_script_exec_ast(ctx_jit)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(42.0)) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should call user function in a loop") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      check((toad_script_run_jit(ctx, "function add(a, b) { return a + b; }"
                                    "sum = 0; for (i = 0; i < 10; i += 1) { sum = add(sum, i); }")) == (0));
      check(fabs((double)(toad_script_get_num(ctx, "sum")) - (double)(45.0)) <= (double)(EPS));
      toad_script_free(ctx);
    }

    it("should match interpreter user function results") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "function square(x) { return x * x; }"
                           "sum = 0; for (i = 1; i <= 5; i += 1) { sum += square(i); }";
      toad_script_run(ctx_interp, script);
      toad_script_run_jit(ctx_jit, script);
      check(fabs((double)(toad_script_get_num(ctx_jit, "sum")) - (double)(toad_script_get_num(ctx_interp, "sum"))) <= (double)(EPS));
      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for default function arguments") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "function add(x, y = 10) { return x + y; }"
                           "function greet(name = \"world\") { return name; }"
                           "result = add(5) + add(5, 20);"
                           "label = greet();";
      check((toad_script_run(ctx_interp, script)) == (0));
      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(40.0)) <= (double)(EPS));
      check(strcmp((toad_script_get_str(ctx_jit, "label")), (toad_script_get_str(ctx_interp, "label"))) == 0);
      check(strcmp((toad_script_get_str(ctx_jit, "label")), ("world")) == 0);
      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for pipe operator calls") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "function add1(x) { return x + 1; }"
                           "function mul2(x) { return x * 2; }"
                           "result = 3 |> add1() |> mul2();";
      check((toad_script_run(ctx_interp, script)) == (0));
      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(8.0)) <= (double)(EPS));
      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for rest parameters") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "function sum(...args) {"
                           "  total = 0;"
                           "  for (v in args) { total += v; }"
                           "  return total;"
                           "}"
                           "mul = (m, ...rest) => {"
                           "  total = 0;"
                           "  for (v in rest) { total += v; }"
                           "  return total * m;"
                           "};"
                           "result = sum(1, 2, 3, 4) + mul(10, 1, 2, 3);";
      check((toad_script_run(ctx_interp, script)) == (0));
      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(70.0)) <= (double)(EPS));
      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for mixed rest values and list spread") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "function inspect(...args) {"
                           "  return is_list(args) * 1000 + (args[0] == \"x\") * 100 + "
                           "         args[1].code * 10 + args.length();"
                           "}"
                           "function unpack(a, b, c) { return (a == \"x\") * 100 + b.code * 10 + c; }"
                           "values = list(\"x\", map {code: 4}, 2);"
                           "result = inspect(\"x\", map {code: 4}) + unpack(...values);";
      check((toad_script_run(ctx_interp, script)) == (0));
      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(1284.0)) <= (double)(EPS));
      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for while in script function bodies") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "function calc(n) {"
                           "  total = 0;"
                           "  i = 0;"
                           "  while (i <= n) {"
                           "    if (i == 2) { i += 1; continue; }"
                           "    total += i;"
                           "    if (total > 8) { break; }"
                           "    i += 1;"
                           "  }"
                           "  return total;"
                           "}"
                           "result = calc(6);";
      check((toad_script_run(ctx_interp, script)) == (0));
      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(13.0)) <= (double)(EPS));
      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for for and do-while in script function bodies") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "function calc(n) {"
                           "  total = 0;"
                           "  for (i = 0; i < n; i += 1) { total += i; }"
                           "  j = 0;"
                           "  do { total += 2; j += 1; } while (j < 3);"
                           "  return total;"
                           "}"
                           "result = calc(5);";
      check((toad_script_run(ctx_interp, script)) == (0));
      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(16.0)) <= (double)(EPS));
      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for for-in in script function bodies") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "function collect(v, l, m) {"
                           "  total = 0;"
                           "  for (x in v) { total += x; }"
                           "  for (y in l) { total += y; }"
                           "  for (k in m) { total += m[k]; }"
                           "  return total;"
                           "}"
                           "result = collect([1, 2], list(3, 4), map {a: 5, b: 6});";
      check((toad_script_run(ctx_interp, script)) == (0));
      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(21.0)) <= (double)(EPS));
      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for switch in script function bodies") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "function choose(x) {"
                           "  switch (x) {"
                           "    case 1: { return 10; }"
                           "    case \"a\": { return 20; }"
                           "    default: { return 30; }"
                           "  }"
                           "}"
                           "result = choose(1) + choose(\"a\") + choose(0);";
      check((toad_script_run(ctx_interp, script)) == (0));
      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(60.0)) <= (double)(EPS));
      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for destructuring in script function bodies") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "function unpack() {"
                           "  [a, b, ...rest] = [10, 20, 30, 40];"
                           "  map {x, ...extra} = map {x: 1, y: 2, z: 3};"
                           "  return a + b + rest[0] + rest[1] + x + extra.y + extra.z;"
                           "}"
                           "result = unpack();";
      check((toad_script_run(ctx_interp, script)) == (0));
      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(106.0)) <= (double)(EPS));
      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for nested named functions in script bodies") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "function outer(base) {"
                           "  function inner(x) { return base + x; }"
                           "  return inner(2);"
                           "}"
                           "result = outer(40);";
      check((toad_script_run(ctx_interp, script)) == (0));
      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(42.0)) <= (double)(EPS));
      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for nested closures returned from script bodies") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "function make(base) {"
                           "  return (x) => {"
                           "    function adjust(y) { return base + y; }"
                           "    return adjust(x);"
                           "  };"
                           "}"
                           "add = make(40);"
                           "result = add(2);";
      check((toad_script_run(ctx_interp, script)) == (0));
      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(42.0)) <= (double)(EPS));
      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }
  }

  describe("OOP helper lowering") {

    it("should match interpreter for CMeta-admitted typed number slots") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "class Point {"
                           "  x: number = 1.0;"
                           "  y: number = 2.0;"
                           "};"
                           "p = Point();"
                           "p.x = 4.5;"
                           "result = p.x + p.y;";

      check((toad_script_run(ctx_interp, script)) == (0));
      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) -
                 (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(6.5)) <=
            (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should refresh typed numeric field slots after receiver reassignment") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script =
          "class Point {"
          "  x: number = 1.0;"
          "  y: number = 2.0;"
          "};"
          "class Reordered {"
          "  y: number = 30.0;"
          "  x: number = 40.0;"
          "};"
          "p = Point();"
          "first = p.x;"
          "p = Reordered();"
          "second = p.x;"
          "result = first + second;";

      check((toad_script_run(ctx_interp, script)) == (0));
      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_interp, "result")) - (double)(41.0)) <=
            (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) -
                 (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should preserve int64 fields outside the double slot fast path") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "class Counter {"
                           "  value: int64 = 1;"
                           "};"
                           "c = Counter();"
                           "c.value = 41;"
                           "is_i64 = (typeof(c.value) == \"int64\");"
                           "result = c.value + 1;";

      check((toad_script_run(ctx_interp, script)) == (0));
      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check_equal(toad_script_get_num(ctx_jit, "is_i64"), 1.0);
      check_equal(toad_script_get_num(ctx_jit, "is_i64"), toad_script_get_num(ctx_interp, "is_i64"));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(42.0)) <=
            (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should keep untyped fields dynamic instead of freezing a numeric slot") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "class Box {"
                           "  constructor(v) { this.value = v; }"
                           "};"
                           "b = Box(1);"
                           "b.value = \"dynamic\";"
                           "is_string = (typeof(b.value) == \"string\");";

      check((toad_script_run(ctx_interp, script)) == (0));
      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check_equal(toad_script_get_num(ctx_jit, "is_string"), 1.0);
      check_equal(toad_script_get_num(ctx_jit, "is_string"), toad_script_get_num(ctx_interp, "is_string"));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should assign to typed bool fields from to_bool") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "class Result {"
                           "  value: bool;"
                           "  get() { return this.value; }"
                           "};"
                           "result = Result();"
                           "result.value = to_bool(\"YES\");"
                           "flag = result.get();";

      check((toad_script_run(ctx_interp, script)) == (0));
      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_interp, "flag")) - (double)(1.0)) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "flag")) - (double)(1.0)) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for bound methods stored in variables") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "class Counter {"
                           "  constructor(value) { this.value = value; }"
                           "  next() { this.value = this.value + 1; return this.value; }"
                           "};"
                           "counter = Counter(41);"
                           "next = counter.next;"
                           "result = next();";

      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check((toad_script_run(ctx_interp, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(42.0)) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for isolated instance fields") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "class Box {"
                           "  constructor(value) { this.value = value; }"
                           "  set(value) { this.value = value; }"
                           "  get() { return this.value; }"
                           "};"
                           "a = Box(1);"
                           "b = Box(2);"
                           "a.set(40);"
                           "result = a.get() + b.get();";

      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check((toad_script_run(ctx_interp, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(42.0)) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter when constructors return explicit values") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "class Counter {"
                           "  constructor(value) { this.value = value; return 999; }"
                           "  get() { return this.value; }"
                           "};"
                           "c = Counter(42);"
                           "result = is_instance(c) * 100 + c.get();";

      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check((toad_script_run(ctx_interp, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(142.0)) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for instance field slots after shape growth") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "class Pair {"
                           "  constructor(a) { this.a = a; }"
                           "  add_b(b) { this.b = b; }"
                           "  set_a(a) { this.a = a; }"
                           "  sum() { return this.a + this.b; }"
                           "};"
                           "p = Pair(1);"
                           "p.add_b(2);"
                           "p.set_a(40);"
                           "result = p.sum();";

      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check((toad_script_run(ctx_interp, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(42.0)) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for inherited field slots after child shape growth") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "class Base {"
                           "  constructor(value) { this.base = value; }"
                           "  get_base() { return this.base; }"
                           "};"
                           "seed = Base(1);"
                           "class Child extends Base {"
                           "  constructor(value) { this.extra = value + 1; super(value); }"
                           "  set_base(value) { this.base = value; }"
                           "  set_extra(value) { this.extra = value; }"
                           "  get_extra() { return this.extra; }"
                           "};"
                           "child = Child(20);"
                           "child.set_extra(2);"
                           "child.set_base(40);"
                           "result = child.get_base() + child.get_extra();";

      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check((toad_script_run(ctx_interp, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(42.0)) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for overloaded OOP methods by arity") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "class Base {"
                           "  value() { return 1; }"
                           "  value(x) { return x + 1; }"
                           "  value(x, y) { return x + y + 1; }"
                           "  static seed() { return 1; }"
                           "  static seed(x) { return x + 1; }"
                           "};"
                           "class Child extends Base {"
                           "  value(x) { return super.value() + super.value(x) + super.value(x, 20); }"
                           "};"
                           "c = Child();"
                           "b = Base();"
                           "result = c.value(10) + b.value(10, 20) + "
                           "Base.seed() + Base.seed(8);";

      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check((toad_script_run(ctx_interp, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(84.0)) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for overloaded OOP methods by argument type") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "class Token {};"
                           "class Counter {"
                           "  value(x) { return 0; }"
                           "  value(x: number) { return 1; }"
                           "  value(x: string) { return 2; }"
                           "  value(x: list) { return 4; }"
                           "  value(x: map) { return 8; }"
                           "  value(x: class) { return 16; }"
                           "  value(x: function) { return 32; }"
                           "  value(x: null) { return 64; }"
                           "};"
                           "c = Counter();"
                           "fn = () => 1;"
                           "result = c.value(41) + "
                           "c.value(\"x\") + "
                           "c.value(list(1)) + "
                           "c.value(map {x: 1}) + "
                           "c.value(Token) + "
                           "c.value(fn) + "
                           "c.value(null);";

      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check((toad_script_run(ctx_interp, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(127.0)) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for overloaded OOP methods by class type") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "class Shape {};"
                           "class Circle extends Shape {};"
                           "class Square extends Shape {};"
                           "class Picker {"
                           "  value(x) { return 1; }"
                           "  value(x: Shape) { return 20; }"
                           "  value(x: Circle) { return 400; }"
                           "};"
                           "p = Picker();"
                           "c = Circle();"
                           "s = Square();"
                           "result = p.value(c) * 100 + p.value(s) * 10 + p.value(null);";

      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check((toad_script_run(ctx_interp, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(40201.0)) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for overloaded OOP constructors") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "class Token {};"
                           "class Counter {"
                           "  constructor(value) { this.value = 0; }"
                           "  constructor(value: number) { this.value = 1; }"
                           "  constructor(value: string) { this.value = 2; }"
                           "  constructor(value: list) { this.value = 4; }"
                           "  constructor(value: map) { this.value = 8; }"
                           "  constructor(value: class) { this.value = 16; }"
                           "  constructor(value: function) { this.value = 32; }"
                           "  constructor(value: null) { this.value = 64; }"
                           "  get() { return this.value; }"
                           "};"
                           "fn = () => 1;"
                           "result = Counter(41).get() + "
                           "Counter(\"x\").get() + "
                           "Counter(list(1)).get() + "
                           "Counter(map {x: 1}).get() + "
                           "Counter(Token).get() + "
                           "Counter(fn).get() + "
                           "Counter(null).get();";

      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check((toad_script_run(ctx_interp, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(127.0)) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for OOP class aliases") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "class Point {"
                           "  constructor(x, y) { this.x = x; this.y = y; }"
                           "  sum() { return this.x + this.y; }"
                           "};"
                           "Alias = Point;"
                           "p = Alias(20, 1);"
                           "q = new Alias(10, 11);"
                           "result = p.sum() + q.sum() + (p instanceof Alias);";

      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check((toad_script_run(ctx_interp, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(43.0)) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for OOP class closures") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "function make_counter_class(offset) {"
                           "  class Counter {"
                           "    constructor(base) { this.base = base; }"
                           "    value() { return this.base + offset; }"
                           "    static add(base) { return base + offset; }"
                           "  };"
                           "  return Counter;"
                           "};"
                           "CounterClass = make_counter_class(2);"
                           "counter = CounterClass(20);"
                           "result = counter.value() + CounterClass.add(18);";

      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check((toad_script_run(ctx_interp, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(42.0)) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for stored static methods with super") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "class Base {"
                           "  static value(x) { return x + 1; }"
                           "};"
                           "class Child extends Base {"
                           "  static value(x) { return super.value(x) * 2; }"
                           "};"
                           "value = Child.value;"
                           "result = value(20);";

      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check((toad_script_run(ctx_interp, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(42.0)) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for overloaded static super methods by type") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "class Token {};"
                           "class Base {"
                           "  static value(x) { return 0; }"
                           "  static value(x: number) { return 1; }"
                           "  static value(x: string) { return 2; }"
                           "  static value(x: list) { return 4; }"
                           "  static value(x: map) { return 8; }"
                           "  static value(x: class) { return 16; }"
                           "  static value(x: function) { return 32; }"
                           "  static value(x: null) { return 64; }"
                           "};"
                           "class Child extends Base {"
                           "  static value(x) { return super.value(x); }"
                           "};"
                           "fn = () => 1;"
                           "result = Child.value(41) + "
                           "Child.value(\"x\") + "
                           "Child.value(list(1)) + "
                           "Child.value(map {x: 1}) + "
                           "Child.value(Token) + "
                           "Child.value(fn) + "
                           "Child.value(null);";

      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check((toad_script_run(ctx_interp, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(127.0)) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for inherited static methods") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "class Base {"
                           "  static value() { return 40; }"
                           "};"
                           "class Child extends Base {};"
                           "result = Child.value() + 2;";

      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check((toad_script_run(ctx_interp, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(42.0)) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for stored static methods") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "class Math2 {"
                           "  static add(a, b) { return a + b; }"
                           "};"
                           "add = Math2.add;"
                           "result = add(20, 22);";

      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check((toad_script_run(ctx_interp, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(42.0)) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for bound methods returned from functions") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "class Counter {"
                           "  constructor(value) { this.value = value; }"
                           "  add(delta) { return this.value + delta; }"
                           "};"
                           "function make_add(value) {"
                           "  counter = Counter(value);"
                           "  return counter.add;"
                           "};"
                           "add = make_add(40);"
                           "result = add(2);";

      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check((toad_script_run(ctx_interp, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(42.0)) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for bound methods of local classes returned from functions") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "function make_add(value) {"
                           "  class Counter {"
                           "    constructor(value) { this.value = value; }"
                           "    add(delta) { return this.value + delta; }"
                           "  };"
                           "  counter = Counter(value);"
                           "  return counter.add;"
                           "};"
                           "add = make_add(40);"
                           "result = add(2);";

      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check((toad_script_run(ctx_interp, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(42.0)) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for overloaded static methods by class type") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "class Shape {};"
                           "class Circle extends Shape {};"
                           "class Square extends Shape {};"
                           "class Picker {"
                           "  static value(x) { return 1; }"
                           "  static value(x: Shape) { return 20; }"
                           "  static value(x: Circle) { return 400; }"
                           "};"
                           "result = Picker.value(Circle()) * 100 + "
                           "Picker.value(Square()) * 10 + Picker.value(null);";

      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check((toad_script_run(ctx_interp, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(40201.0)) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for overloaded static methods by primitive type") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "class Token {};"
                           "class Picker {"
                           "  static value(x) { return 0; }"
                           "  static value(x: number) { return 1; }"
                           "  static value(x: string) { return 2; }"
                           "  static value(x: list) { return 4; }"
                           "  static value(x: map) { return 8; }"
                           "  static value(x: class) { return 16; }"
                           "  static value(x: function) { return 32; }"
                           "  static value(x: null) { return 64; }"
                           "};"
                           "fn = () => 1;"
                           "result = Picker.value(41) + "
                           "Picker.value(\"x\") + "
                           "Picker.value(list(1)) + "
                           "Picker.value(map {x: 1}) + "
                           "Picker.value(Token) + "
                           "Picker.value(fn) + "
                           "Picker.value(null);";

      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check((toad_script_run(ctx_interp, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(127.0)) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for static methods returned from closures") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "function make_value() {"
                           "  offset = 2;"
                           "  class Counter { static value(base) { return base + offset; } };"
                           "  return Counter.value;"
                           "};"
                           "value = make_value();"
                           "result = value(40);";

      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check((toad_script_run(ctx_interp, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(42.0)) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for inherited super owner context") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "class Base {"
                           "  value() { return 1; }"
                           "};"
                           "class Middle extends Base {"
                           "  value() { return super.value() + 1; }"
                           "};"
                           "class Child extends Middle {};"
                           "child = Child();"
                           "result = child.value() * 21;";

      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check((toad_script_run(ctx_interp, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(42.0)) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for constructors capturing enclosing variables") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "function make_counter(value) {"
                           "  offset = 2;"
                           "  class Counter {"
                           "    constructor(start) { this.value = start + offset; }"
                           "    get() { return this.value; }"
                           "  };"
                           "  return Counter(value);"
                           "};"
                           "counter = make_counter(40);"
                           "result = counter.get();";

      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check((toad_script_run(ctx_interp, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(42.0)) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for instance methods capturing enclosing variables") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "function make_counter(value) {"
                           "  offset = 2;"
                           "  class Counter {"
                           "    constructor(value) { this.value = value; }"
                           "    get() { return this.value + offset; }"
                           "  };"
                           "  return Counter(value);"
                           "};"
                           "counter = make_counter(40);"
                           "result = counter.get();";

      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check((toad_script_run(ctx_interp, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(42.0)) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for inherited static fields") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "class Base {};"
                           "Base.value = 40;"
                           "class Child extends Base {};"
                           "Child.extra = 1;"
                           "result = Child.value + Child.extra + 1;";

      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check((toad_script_run(ctx_interp, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(42.0)) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for OOP type predicates") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "class Counter {"
                           "  get() { return 1; }"
                           "};"
                           "c = Counter();"
                           "result = is_class(Counter) * 100 + is_instance(c) * 10 + "
                           "is_function(c.get);";

      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check((toad_script_run(ctx_interp, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(111.0)) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for OOP typeof comparisons") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "class Counter {"
                           "  get() { return 1; }"
                           "};"
                           "c = Counter();"
                           "result = (typeof(Counter) == \"class\") * 1000 + "
                           "(typeof(c) == \"instance\") * 100 + "
                           "(typeof(c.get) == \"function\") * 10 + "
                           "(typeof(c) != \"class\");";

      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check((toad_script_run(ctx_interp, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(1111.0)) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should preserve typed class field values through JIT assignments") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "class Result {"
                           "  text: string;"
                           "  flag: bool;"
                           "  count: int64;"
                           "  details: map;"
                           "};"
                           "payload = Result();"
                           "payload.text = \"ok\";"
                           "payload.flag = true;"
                           "payload.count = 7;"
                           "payload.details = map { value: 42 };"
                           "text_value = payload.text;"
                           "result = payload.flag * 100 + payload.count + payload.details.value;";

      check((toad_script_run(ctx_interp, script)) == (0));
      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check(strcmp((toad_script_get_str(ctx_jit, "text_value")), (toad_script_get_str(ctx_interp, "text_value"))) == 0);
      check(strcmp((toad_script_get_str(ctx_jit, "text_value")), ("ok")) == 0);
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(149.0)) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should preserve strings returned by imported IO functions") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "import(\"io\");"
                           "class Result { platform: string; };"
                           "payload = Result();"
                           "payload.platform = io.os_name();"
                           "result = payload.platform;";

      check((toad_script_run_jit(ctx, script)) == (0));
      check(((int)(strlen(toad_script_get_str(ctx, "result")) > 0)) == (1));

      toad_script_free(ctx);
    }

    it("should match interpreter for OOP predicates on returned values") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "function make_counter_class() {"
                           "  class Counter {"
                           "    get() { return 1; }"
                           "  };"
                           "  return Counter;"
                           "};"
                           "CounterClass = make_counter_class();"
                           "counter = CounterClass();"
                           "OtherClass = make_counter_class();"
                           "other = OtherClass();"
                           "result = is_class(CounterClass) * 100 + "
                           "is_instance(other) * 10 + "
                           "is_function(counter.get);";

      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check((toad_script_run(ctx_interp, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(111.0)) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for OOP predicates on map member values") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "function make_bundle() {"
                           "  class Counter { get() { return 1; } };"
                           "  return map{ Counter: Counter, make: function() { return Counter(); } };"
                           "};"
                           "bundle = make_bundle();"
                           "result = is_class(bundle.Counter) * 100 + "
                           "is_function(bundle.make) * 10 + "
                           "(typeof(bundle.Counter) == \"class\");";

      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check((toad_script_run(ctx_interp, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(111.0)) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for OOP predicates on chain member values") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "class Box {"
                           "  constructor(value) { this.value = value; }"
                           "};"
                           "class Maker {"
                           "  make_class() {"
                           "    class Counter { get() { return 1; } };"
                           "    return Box(Counter);"
                           "  }"
                           "  make_instance() {"
                           "    class Counter { get() { return 1; } };"
                           "    return Box(Counter());"
                           "  }"
                           "  make_method() {"
                           "    class Counter { get() { return 1; } };"
                           "    counter = Counter();"
                           "    return Box(counter.get);"
                           "  }"
                           "};"
                           "result = is_class(Maker().make_class().value) * 100 + "
                           "is_instance(Maker().make_instance().value) * 10 + "
                           "is_function(Maker().make_method().value);";

      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check((toad_script_run(ctx_interp, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(111.0)) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for list spread in instance method calls") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "class Counter {"
                           "  value(a, b, c) { return (a == \"x\") * 100 + b.code * 10 + c; }"
                           "};"
                           "args = list(\"x\", map {code: 4}, 2);"
                           "result = Counter().value(...args);";

      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check((toad_script_run(ctx_interp, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(142.0)) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for class aliases in extends clauses") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "class Base { value() { return 1; } };"
                           "class OtherBase { value() { return 42; } };"
                           "Base = OtherBase;"
                           "class Child extends Base {};"
                           "child = Child();"
                           "result = child.value();";

      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check((toad_script_run(ctx_interp, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(42.0)) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for super method calls") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "class Base {"
                           "  value(x) { return x + 1; }"
                           "};"
                           "class Child extends Base {"
                           "  value(x) { return super.value(x) * 2; }"
                           "};"
                           "c = Child();"
                           "result = c.value(10);";

      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check((toad_script_run(ctx_interp, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(22.0)) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for overloaded super methods by type") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "class Token {};"
                           "class Base {"
                           "  value(x) { return 0; }"
                           "  value(x: number) { return 1; }"
                           "  value(x: string) { return 2; }"
                           "  value(x: list) { return 4; }"
                           "  value(x: map) { return 8; }"
                           "  value(x: class) { return 16; }"
                           "  value(x: function) { return 32; }"
                           "  value(x: null) { return 64; }"
                           "};"
                           "class Child extends Base {"
                           "  value(x) { return super.value(x); }"
                           "};"
                           "c = Child();"
                           "fn = () => 1;"
                           "result = c.value(41) + "
                           "c.value(\"x\") + "
                           "c.value(list(1)) + "
                           "c.value(map {x: 1}) + "
                           "c.value(Token) + "
                           "c.value(fn) + "
                           "c.value(null);";

      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check((toad_script_run(ctx_interp, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(127.0)) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for list spread in super method calls") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "class Base {"
                           "  value(a, b, c) { return (a == \"x\") * 100 + b.code * 10 + c; }"
                           "};"
                           "class Child extends Base {"
                           "  value(args) { return super.value(...args); }"
                           "};"
                           "result = Child().value(list(\"x\", map {code: 4}, 2));";

      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check((toad_script_run(ctx_interp, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(142.0)) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for super instance methods stored in locals") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "class Base {"
                           "  value(x) { return x + 1; }"
                           "};"
                           "class Child extends Base {"
                           "  value(x) {"
                           "    parent = super.value;"
                           "    return parent(x) * 2;"
                           "  }"
                           "};"
                           "child = Child();"
                           "result = child.value(20);";

      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check((toad_script_run(ctx_interp, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(42.0)) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for super instance field reads") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "class Base {"
                           "  constructor(value) { this.value = value; }"
                           "};"
                           "class Child extends Base {"
                           "  constructor(value) { super(value); this.extra = 2; }"
                           "  get() { return super.value + this.extra; }"
                           "};"
                           "result = Child(40).get();";

      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check((toad_script_run(ctx_interp, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(42.0)) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for super instance field assignments") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "class Base {"
                           "  constructor(value) { this.value = value; }"
                           "  get() { return this.value; }"
                           "};"
                           "class Child extends Base {"
                           "  set(value) { super.value = value; }"
                           "};"
                           "c = Child(1);"
                           "c.set(42);"
                           "result = c.get();";

      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check((toad_script_run(ctx_interp, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(42.0)) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for super static methods stored in locals") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "class Base {"
                           "  static value(x) { return x + 1; }"
                           "};"
                           "class Child extends Base {"
                           "  static value(x) {"
                           "    parent = super.value;"
                           "    return parent(x) * 2;"
                           "  }"
                           "};"
                           "result = Child.value(20);";

      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check((toad_script_run(ctx_interp, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(42.0)) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for class call receivers") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "class Child { value() { return 42; } };"
                           "result = Child().value();";

      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check((toad_script_run(ctx_interp, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(42.0)) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for direct instanceof receivers") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "class Base {};"
                           "class Child extends Base {};"
                           "Alias = Child;"
                           "BaseAlias = Base;"
                           "result = (Child() instanceof Child) * 100 + "
                           "(new Alias() instanceof BaseAlias) * 10 + "
                           "(Alias() instanceof Base);";

      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check((toad_script_run(ctx_interp, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(111.0)) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for class aliases with instanceof") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "class Animal {};"
                           "class Dog extends Animal {};"
                           "AnimalAlias = Animal;"
                           "DogAlias = Dog;"
                           "dog = DogAlias();"
                           "result = (dog instanceof DogAlias) * 10 + "
                           "(dog instanceof AnimalAlias);";

      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check((toad_script_run(ctx_interp, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(11.0)) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for parent constructors with instanceof") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "class Animal {"
                           "  constructor(base) { this.base = base; }"
                           "  base_score() { return this.base + 1; }"
                           "};"
                           "class Dog extends Animal {"
                           "  constructor(base, weight) { super(base); this.weight = weight; }"
                           "  score() { return this.base_score() + this.weight; }"
                           "};"
                           "dog = Dog(8, 1);"
                           "result = dog.score() + (dog instanceof Dog) * 10 + "
                           "(dog instanceof Animal) * 100;";

      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check((toad_script_run(ctx_interp, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(120.0)) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for override and final method checks") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "class Base { final seed() { return 1; } value() { return 40; } };"
                           "class Child extends Base {"
                           "  override value() { return super.value() + 2; }"
                           "};"
                           "result = Child().value();";

      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check((toad_script_run(ctx_interp, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(42.0)) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for typed override methods") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "class Base { value(x: map) { return 40; } value(x: null) { return 1; } };"
                           "class Child extends Base {"
                           "  override value(x: map) { return super.value(x) + 2; }"
                           "};"
                           "result = Child().value(map {x: 1});";

      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check((toad_script_run(ctx_interp, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(42.0)) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should reject invalid override methods in JIT") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "class Base {};"
                           "class Child extends Base { override value() { return 1; } };"
                           "result = Child().value();";

      check((toad_script_run_jit(ctx, script)) == (-1));
      check(((int)toad_script_get_error_code(ctx)) == ((int)TOAD_SCRIPT_ERROR_RUNTIME));
      check_not_null(strstr(toad_script_get_error(ctx), "override"));

      toad_script_free(ctx);
    }

    it("should reject typed override methods without matching parent signatures in JIT") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "class Base { value(x: null) { return 1; } };"
                           "class Child extends Base { override value(x: map) { return 2; } };"
                           "result = Child().value(map {x: 1});";

      check((toad_script_run_jit(ctx, script)) == (-1));
      check(((int)toad_script_get_error_code(ctx)) == ((int)TOAD_SCRIPT_ERROR_RUNTIME));
      check_not_null(strstr(toad_script_get_error(ctx), "override"));

      toad_script_free(ctx);
    }

    it("should reject extending final classes in JIT") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "final class Base {};"
                           "class Child extends Base {};"
                           "result = Child();";

      check((toad_script_run_jit(ctx, script)) == (-1));
      check(((int)toad_script_get_error_code(ctx)) == ((int)TOAD_SCRIPT_ERROR_RUNTIME));
      check_not_null(strstr(toad_script_get_error(ctx), "final class"));

      toad_script_free(ctx);
    }

    it("should reject overriding final methods in JIT") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "class Base { final value() { return 1; } };"
                           "class Child extends Base { value() { return 2; } };"
                           "result = Child().value();";

      check((toad_script_run_jit(ctx, script)) == (-1));
      check(((int)toad_script_get_error_code(ctx)) == ((int)TOAD_SCRIPT_ERROR_RUNTIME));
      check_not_null(strstr(toad_script_get_error(ctx), "final method"));

      toad_script_free(ctx);
    }

    it("should reject overriding final typed methods with matching signatures in JIT") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "class Base { final value(x: map) { return 1; } value(x: null) { return 2; } };"
                           "class Child extends Base { value(x: map) { return 3; } };"
                           "result = Child().value(map {x: 1});";

      check((toad_script_run_jit(ctx, script)) == (-1));
      check(((int)toad_script_get_error_code(ctx)) == ((int)TOAD_SCRIPT_ERROR_RUNTIME));
      check_not_null(strstr(toad_script_get_error(ctx), "final method"));

      toad_script_free(ctx);
    }

    it("should match interpreter for overloaded parent constructors through super") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "class Base {"
                           "  constructor() { this.value = 1; }"
                           "  constructor(value) { this.value = value; }"
                           "};"
                           "class Child extends Base {"
                           "  constructor(value) { super(value); }"
                           "  get() { return this.value; }"
                           "};"
                           "result = Child(42).get();";

      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check((toad_script_run(ctx_interp, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(42.0)) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for overloaded parent constructors through super by type") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "class Token {};"
                           "class Base {"
                           "  constructor(value) { this.value = 0; }"
                           "  constructor(value: number) { this.value = 1; }"
                           "  constructor(value: string) { this.value = 2; }"
                           "  constructor(value: list) { this.value = 4; }"
                           "  constructor(value: map) { this.value = 8; }"
                           "  constructor(value: class) { this.value = 16; }"
                           "  constructor(value: function) { this.value = 32; }"
                           "  constructor(value: null) { this.value = 64; }"
                           "};"
                           "class Child extends Base {"
                           "  constructor(value) { super(value); }"
                           "  get() { return this.value; }"
                           "};"
                           "fn = () => 1;"
                           "result = Child(41).get() + "
                           "Child(\"x\").get() + "
                           "Child(list(1)).get() + "
                           "Child(map {x: 1}).get() + "
                           "Child(Token).get() + "
                           "Child(fn).get() + "
                           "Child(null).get();";

      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check((toad_script_run(ctx_interp, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(127.0)) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for list spread in constructor calls") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "class Counter {"
                           "  constructor(a, b, c) {"
                           "    this.value = (a == \"x\") * 100 + b.code * 10 + c;"
                           "  }"
                           "  get() { return this.value; }"
                           "};"
                           "args = list(\"x\", map {code: 4}, 2);"
                           "result = Counter(...args).get();";

      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check((toad_script_run(ctx_interp, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(142.0)) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for inherited default constructors") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "class Animal {"
                           "  constructor(base, weight) { this.base = base; this.weight = weight; }"
                           "  score() { return this.base + this.weight; }"
                           "};"
                           "class Dog extends Animal {};"
                           "dog = Dog(20, 22);"
                           "result = dog.score() + (dog instanceof Animal);";

      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check((toad_script_run(ctx_interp, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(43.0)) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for functions returning external OOP instances") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "class Base {};"
                           "class Child extends Base { value() { return 1; } };"
                           "function make_child() { return Child(); }"
                           "result = (make_child() instanceof Child) * 100 + "
                           "(make_child() instanceof Base) * 10 + "
                           "make_child().value();";

      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check((toad_script_run(ctx_interp, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(111.0)) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for functions returning external class values") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "class Child { value() { return 42; } };"
                           "function make_child_class() { return Child; }"
                           "ChildClass = make_child_class();"
                           "child = ChildClass();"
                           "result = child.value() + is_class(ChildClass);";

      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check((toad_script_run(ctx_interp, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(43.0)) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for function-returned instance receivers") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "function make_counter(start) {"
                           "  class Counter {"
                           "    constructor(value) { this.value = value; }"
                           "    next() { this.value = this.value + 1; return this.value; }"
                           "  };"
                           "  return Counter(start);"
                           "};"
                           "result = make_counter(41).next();";

      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check((toad_script_run(ctx_interp, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(42.0)) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for super through inherited default constructors") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "class Base {"
                           "  constructor(value) { this.value = value; }"
                           "};"
                           "class Middle extends Base {};"
                           "class Child extends Middle {"
                           "  constructor(value) { super(value + 1); }"
                           "  get() { return this.value; }"
                           "};"
                           "c = Child(41);"
                           "result = c.get();";

      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check((toad_script_run(ctx_interp, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(42.0)) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for chained super constructors") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "class Base {"
                           "  constructor(value) { this.value = value; }"
                           "};"
                           "class Middle extends Base {"
                           "  constructor(value) { super(value + 1); }"
                           "};"
                           "class Child extends Middle {"
                           "  constructor(value) { super(value + 1); }"
                           "  get() { return this.value; }"
                           "};"
                           "c = Child(40);"
                           "result = c.get();";

      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check((toad_script_run(ctx_interp, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(42.0)) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for concrete subclasses of abstract classes") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "abstract class Shape { abstract area(); };"
                           "class Square extends Shape {"
                           "  constructor(size) { this.size = size; }"
                           "  area() { return this.size * this.size; }"
                           "};"
                           "s = Square(6);"
                           "result = s.area() + 6;";

      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check((toad_script_run(ctx_interp, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(42.0)) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for keyword typed abstract method implementations") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "abstract class Handler {"
                           "  abstract accept(x: map);"
                           "  abstract make(x: null);"
                           "};"
                           "class Good extends Handler {"
                           "  accept(x: map) { return 40; }"
                           "  make(x: null) { return 2; }"
                           "};"
                           "g = Good();"
                           "result = g.accept(map {x: 1}) + g.make(null);";

      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check((toad_script_run(ctx_interp, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(42.0)) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for classes implementing interfaces") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "interface HasArea { area(); };"
                           "interface HasPerimeter { perimeter(); };"
                           "class Square implements HasArea, HasPerimeter {"
                           "  constructor(size) { this.size = size; }"
                           "  area() { return this.size * this.size; }"
                           "  perimeter() { return this.size * 4; }"
                           "};"
                           "s = Square(6);"
                           "result = s.area() + s.perimeter();";

      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check((toad_script_run(ctx_interp, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(60.0)) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for static interface method implementations") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "interface Factory { static make(); };"
                           "class Base { static seed() { return 20; } };"
                           "class Counter extends Base implements Factory {"
                           "  static make() { return Counter.seed() + 22; }"
                           "};"
                           "result = Counter.make();";

      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check((toad_script_run(ctx_interp, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(42.0)) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for inherited static interface methods") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "interface Factory { static make(); };"
                           "class Base { static make() { return 42; } };"
                           "class Child extends Base implements Factory {};"
                           "result = Child.make();";

      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check((toad_script_run(ctx_interp, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(42.0)) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for classes implementing inherited interfaces") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "interface Shape { area(); };"
                           "interface Colored { color(); };"
                           "interface ColoredShape extends Shape, Colored { label(); };"
                           "class Square implements ColoredShape {"
                           "  constructor(size) { this.size = size; }"
                           "  area() { return this.size * this.size; }"
                           "  color() { return 2; }"
                           "  label() { return 4; }"
                           "};"
                           "s = Square(6);"
                           "result = s.area() + s.color() + s.label();";

      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check((toad_script_run(ctx_interp, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(42.0)) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for instanceof with implemented interfaces") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "interface Shape { area(); };"
                           "interface Colored { color(); };"
                           "interface ColoredShape extends Shape, Colored { label(); };"
                           "class Square implements ColoredShape {"
                           "  area() { return 1; }"
                           "  color() { return 2; }"
                           "  label() { return 3; }"
                           "};"
                           "s = Square();"
                           "result = (s instanceof Shape) * 100 + "
                           "(s instanceof Colored) * 10 + "
                           "(s instanceof ColoredShape);";

      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check((toad_script_run(ctx_interp, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(111.0)) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for inherited interface instanceof") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "interface Shape { area(); };"
                           "class Base implements Shape { area() { return 1; } };"
                           "class Child extends Base {};"
                           "c = Child();"
                           "result = (c instanceof Child) * 100 + "
                           "(c instanceof Base) * 10 + "
                           "(c instanceof Shape);";

      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check((toad_script_run(ctx_interp, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(111.0)) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for inherited methods satisfying interfaces") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "interface Shape { area(); };"
                           "class Base { area() { return 42; } };"
                           "class Child extends Base implements Shape {};"
                           "c = Child();"
                           "result = c.area() + (c instanceof Shape);";

      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check((toad_script_run(ctx_interp, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(43.0)) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for inherited typed methods satisfying interfaces") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "interface Shape { area(); };"
                           "interface Handler { handle(x: Shape); };"
                           "class Square implements Shape { area() { return 1; } };"
                           "class Base { handle(x: Shape) { return 42; } };"
                           "class Child extends Base implements Handler {};"
                           "result = Child().handle(Square());";

      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check((toad_script_run(ctx_interp, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(42.0)) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for overloaded OOP methods by interface type") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "interface Shape { area(); };"
                           "interface ColoredShape extends Shape { color(); };"
                           "class Square implements ColoredShape {"
                           "  area() { return 1; }"
                           "  color() { return 2; }"
                           "};"
                           "class Triangle implements Shape { area() { return 3; } };"
                           "class Picker {"
                           "  value(x) { return 1; }"
                           "  value(x: Shape) { return 20; }"
                           "  value(x: ColoredShape) { return 400; }"
                           "};"
                           "p = Picker();"
                           "result = p.value(Square()) * 100 + "
                           "p.value(Triangle()) * 10 + p.value(null);";

      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check((toad_script_run(ctx_interp, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(40201.0)) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for exact typed interface method implementations") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "interface Shape { area(); };"
                           "interface Handler { handle(x: Shape); };"
                           "class Square implements Shape { area() { return 1; } };"
                           "class Good implements Handler {"
                           "  handle(x: Shape) { return 42; }"
                           "};"
                           "result = Good().handle(Square());";

      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check((toad_script_run(ctx_interp, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(42.0)) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for keyword typed interface method implementations") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "interface Handler {"
                           "  accept_map(x: map);"
                           "  accept_class(x: class);"
                           "  accept_function(x: function);"
                           "  accept_null(x: null);"
                           "  static make_map(x: map);"
                           "};"
                           "class Good implements Handler {"
                           "  accept_map(x: map) { return 1; }"
                           "  accept_class(x: class) { return 2; }"
                           "  accept_function(x: function) { return 4; }"
                           "  accept_null(x: null) { return 8; }"
                           "  static make_map(x: map) { return 16; }"
                           "};"
                           "fn = () => 1;"
                           "g = Good();"
                           "result = g.accept_map(map {x: 1}) + "
                           "g.accept_class(Good) + "
                           "g.accept_function(fn) + "
                           "g.accept_null(null) + "
                           "Good.make_map(map {x: 1});";

      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check((toad_script_run(ctx_interp, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(31.0)) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for typed implementations of untyped abstract methods") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "abstract class Base { abstract value(x); };"
                           "class Child extends Base { value(x: number) { return x + 1; } };"
                           "result = Child().value(41);";

      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check((toad_script_run(ctx_interp, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(42.0)) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for returned interface class identity") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "function make_bundle() {"
                           "  interface Shape { area(); };"
                           "  class Square implements Shape { area() { return 1; } };"
                           "  return map{ Shape: Shape, Square: Square };"
                           "};"
                           "bundle = make_bundle();"
                           "ShapeAlias = bundle.Shape;"
                           "SquareAlias = bundle.Square;"
                           "square = SquareAlias();"
                           "result = square instanceof ShapeAlias;";

      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check((toad_script_run(ctx_interp, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(1.0)) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for instanceof with class value member expressions") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "function make_bundle() {"
                           "  interface Shape { area(); };"
                           "  class Square implements Shape { area() { return 1; } };"
                           "  return map{ Shape: Shape, Square: Square, nested: map{ Shape: Shape } };"
                           "};"
                           "bundle = make_bundle();"
                           "SquareAlias = bundle.Square;"
                           "square = SquareAlias();"
                           "result = (square instanceof bundle.Shape) * 10 + "
                           "(square instanceof bundle.nested.Shape);";

      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check((toad_script_run(ctx_interp, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(11.0)) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for callable map member values") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "function make_bundle() {"
                           "  class Counter {"
                           "    constructor(value) { this.value = value; }"
                           "    get() { return this.value; }"
                           "  };"
                           "  return map{ Counter: Counter, add_one: function(x) { return x + 1; } };"
                           "};"
                           "bundle = make_bundle();"
                           "result = bundle.Counter(41).get() + bundle.add_one(0);";

      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check((toad_script_run(ctx_interp, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(42.0)) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for returned interface overload identity") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "function make_bundle() {"
                           "  interface Shape { area(); };"
                           "  class Square implements Shape { area() { return 1; } };"
                           "  class Picker {"
                           "    value(x) { return 1; }"
                           "    value(x: Shape) { return 42; }"
                           "  };"
                           "  return map{ Shape: Shape, Square: Square, Picker: Picker };"
                           "};"
                           "bundle = make_bundle();"
                           "SquareAlias = bundle.Square;"
                           "PickerAlias = bundle.Picker;"
                           "result = PickerAlias().value(SquareAlias());";

      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check((toad_script_run(ctx_interp, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(42.0)) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for same-name interface overload identity") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "interface Shape { global_area(); };"
                           "class Other implements Shape { global_area() { return 1; } };"
                           "function make_bundle() {"
                           "  interface Shape { local_area(); };"
                           "  class Square implements Shape { local_area() { return 1; } };"
                           "  class Picker {"
                           "    value(x) { return 1; }"
                           "    value(x: Shape) { return 42; }"
                           "  };"
                           "  return map{ Square: Square, Picker: Picker };"
                           "};"
                           "bundle = make_bundle();"
                           "SquareAlias = bundle.Square;"
                           "PickerAlias = bundle.Picker;"
                           "result = PickerAlias().value(SquareAlias()) * 100 + "
                           "PickerAlias().value(Other());";

      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check((toad_script_run(ctx_interp, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(4201.0)) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for typed interface requirement identity") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "interface Shape { global_area(); };"
                           "function make_bundle() {"
                           "  interface Shape { local_area(); };"
                           "  interface Handler { handle(x: Shape); };"
                           "  class Square implements Shape { local_area() { return 1; } };"
                           "  return map{ Handler: Handler, Shape: Shape, Square: Square };"
                           "};"
                           "bundle = make_bundle();"
                           "HandlerAlias = bundle.Handler;"
                           "LocalShape = bundle.Shape;"
                           "SquareAlias = bundle.Square;"
                           "class Good implements HandlerAlias {"
                           "  handle(x: LocalShape) { return 42; }"
                           "};"
                           "result = Good().handle(SquareAlias());";

      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check((toad_script_run(ctx_interp, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(42.0)) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for duplicate typed interface requirement identities") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "function make_left() {"
                           "  interface Shape { left(); };"
                           "  interface Handler { handle(x: Shape); };"
                           "  class LeftShape implements Shape { left() { return 1; } };"
                           "  return map{ Shape: Shape, Handler: Handler, LeftShape: LeftShape };"
                           "};"
                           "function make_right() {"
                           "  interface Shape { right(); };"
                           "  interface Handler { handle(x: Shape); };"
                           "  class RightShape implements Shape { right() { return 1; } };"
                           "  return map{ Shape: Shape, Handler: Handler, RightShape: RightShape };"
                           "};"
                           "left = make_left();"
                           "right = make_right();"
                           "LeftHandler = left.Handler;"
                           "RightHandler = right.Handler;"
                           "LeftShape = left.Shape;"
                           "RightShape = right.Shape;"
                           "LeftClass = left.LeftShape;"
                           "RightClass = right.RightShape;"
                           "interface Both extends LeftHandler, RightHandler {};"
                           "class Good implements Both {"
                           "  handle(x: LeftShape) { return 20; }"
                           "  handle(x: RightShape) { return 40; }"
                           "};"
                           "result = Good().handle(LeftClass()) + Good().handle(RightClass());";

      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check((toad_script_run(ctx_interp, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(60.0)) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for interface aliases in implements clauses") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "interface Shape { area(); };"
                           "Alias = Shape;"
                           "class Square implements Alias { area() { return 42; } };"
                           "s = Square();"
                           "result = s.area() + (s instanceof Alias);";

      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check((toad_script_run(ctx_interp, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(43.0)) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for interface aliases in interface extends clauses") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "interface Shape { area(); };"
                           "Alias = Shape;"
                           "interface LabeledShape extends Alias { label(); };"
                           "class Square implements LabeledShape {"
                           "  area() { return 40; }"
                           "  label() { return 2; }"
                           "};"
                           "s = Square();"
                           "result = s.area() + s.label() + (s instanceof Alias);";

      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check((toad_script_run(ctx_interp, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(43.0)) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for OOP instances returned from functions") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "function make_counter(start) {"
                           "  class Counter {"
                           "    constructor(value) { this.value = value; }"
                           "    next() { this.value = this.value + 1; return this.value; }"
                           "  };"
                           "  return Counter(start);"
                           "};"
                           "counter = make_counter(41);"
                           "result = counter.next();";

      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check((toad_script_run(ctx_interp, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(42.0)) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for class value variables shadowing class names") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "class Counter { get() { return 1; } };"
                           "class OtherCounter { get() { return 14; } };"
                           "Counter = OtherCounter;"
                           "a = Counter();"
                           "b = new Counter();"
                           "c = OtherCounter();"
                           "result = a.get() + b.get() + (c instanceof Counter) * 14;";

      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check((toad_script_run(ctx_interp, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(42.0)) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should reject class calls after the class variable is overwritten in JIT") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "class Counter { get() { return 1; } };"
                           "var Counter = 2;"
                           "result = Counter().get();";

      check((toad_script_run_jit(ctx, script)) == (-1));
      check(((int)toad_script_get_error_code(ctx)) == ((int)TOAD_SCRIPT_ERROR_RUNTIME));

      toad_script_free(ctx);
    }

    it("should reject new expressions after the class variable is overwritten in JIT") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "class Counter { get() { return 1; } };"
                           "var Counter = 2;"
                           "result = new Counter();";

      check((toad_script_run_jit(ctx, script)) == (-1));
      check(((int)toad_script_get_error_code(ctx)) == ((int)TOAD_SCRIPT_ERROR_RUNTIME));

      toad_script_free(ctx);
    }

    it("should match interpreter for instanceof after the class variable is overwritten") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "class Counter {};"
                           "c = Counter();"
                           "var Counter = 2;"
                           "result = c instanceof Counter;";

      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check((toad_script_run(ctx_interp, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(0.0)) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for static fields on returned class values") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "function make_counter_class() {"
                           "  class Base {};"
                           "  Base.value = 40;"
                           "  class Counter extends Base {};"
                           "  Counter.extra = 1;"
                           "  return Counter;"
                           "};"
                           "CounterClass = make_counter_class();"
                           "result = CounterClass.value + CounterClass.extra + 1;";

      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check((toad_script_run(ctx_interp, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(42.0)) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for member calls returning class values") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "class Maker {"
                           "  make() {"
                           "    class Counter {"
                           "      constructor(value) { this.value = value; }"
                           "      get() { return this.value; }"
                           "    };"
                           "    return Counter;"
                           "  }"
                           "};"
                           "CounterClass = Maker().make();"
                           "counter = CounterClass(42);"
                           "result = counter.get();";

      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check((toad_script_run(ctx_interp, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(42.0)) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for member calls returning instances") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "class Maker {"
                           "  make(value) {"
                           "    class Counter {"
                           "      constructor(value) { this.value = value; }"
                           "      next() { this.value = this.value + 1; return this.value; }"
                           "    };"
                           "    return Counter(value);"
                           "  }"
                           "};"
                           "counter = Maker().make(41);"
                           "result = counter.next();";

      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check((toad_script_run(ctx_interp, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(42.0)) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for member calls returning bound methods") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "class Maker {"
                           "  make(value) {"
                           "    class Counter {"
                           "      constructor(value) { this.value = value; }"
                           "      add(delta) { return this.value + delta; }"
                           "    };"
                           "    counter = Counter(value);"
                           "    return counter.add;"
                           "  }"
                           "};"
                           "add = Maker().make(40);"
                           "result = add(2);";

      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check((toad_script_run(ctx_interp, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(42.0)) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for member access returning class values from chain receivers") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "class Box {"
                           "  constructor(value) { this.value = value; }"
                           "};"
                           "class Maker {"
                           "  make() {"
                           "    class Counter {"
                           "      constructor(value) { this.value = value; }"
                           "      get() { return this.value; }"
                           "    };"
                           "    box = Box(Counter);"
                           "    return box;"
                           "  }"
                           "};"
                           "CounterClass = Maker().make().value;"
                           "counter = CounterClass(42);"
                           "result = counter.get();";

      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check((toad_script_run(ctx_interp, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(42.0)) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for member access returning instances from chain receivers") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "class Box {"
                           "  constructor(value) { this.value = value; }"
                           "};"
                           "class Maker {"
                           "  make(value) {"
                           "    class Counter {"
                           "      constructor(value) { this.value = value; }"
                           "      next() { this.value = this.value + 1; return this.value; }"
                           "    };"
                           "    box = Box(Counter(value));"
                           "    return box;"
                           "  }"
                           "};"
                           "counter = Maker().make(41).value;"
                           "result = counter.next();";

      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check((toad_script_run(ctx_interp, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(42.0)) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for member access returning bound methods from chain receivers") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "class Box {"
                           "  constructor(value) { this.value = value; }"
                           "};"
                           "class Maker {"
                           "  make(value) {"
                           "    class Counter {"
                           "      constructor(value) { this.value = value; }"
                           "      add(delta) { return this.value + delta; }"
                           "    };"
                           "    counter = Counter(value);"
                           "    box = Box(counter.add);"
                           "    return box;"
                           "  }"
                           "};"
                           "add = Maker().make(40).value;"
                           "result = add(2);";

      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check((toad_script_run(ctx_interp, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(42.0)) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for internal private member access") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "class Counter {"
                           "  constructor(value) { this._value = value; }"
                           "  _add(delta) { this._value = this._value + delta; return this._value; }"
                           "  add2() { return this._add(2); }"
                           "  static init(value) { Counter._seed = value; }"
                           "  static _seed_plus(delta) { return Counter._seed + delta; }"
                           "  static seed_plus(delta) { return Counter._seed_plus(delta); }"
                           "};"
                           "Counter.init(20);"
                           "counter = Counter(20);"
                           "result = counter.add2() + Counter.seed_plus(0);";

      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check((toad_script_run(ctx_interp, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(42.0)) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for declared field access control") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "class Base {"
                           "  protected value = 20;"
                           "  protected static seed = 10;"
                           "};"
                           "class Child extends Base {"
                           "  private extra = 2;"
                           "  private static bonus = 10;"
                           "  add() { this.value = this.value + this.extra; return this.value; }"
                           "  static total() { Child.bonus = Child.bonus + 0; return super.seed + Child.bonus; }"
                           "};"
                           "c = Child();"
                           "result = c.add() + Child.total();";

      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check((toad_script_run(ctx_interp, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(42.0)) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for declared fields without initializers") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "class Box {"
                           "  value;"
                           "};"
                           "b = Box();"
                           "result = is_null(b.value) * 40 + ((b.value == null) * 2);";

      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check((toad_script_run(ctx_interp, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(42.0)) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for declared private fields on returned class values") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "function make_counter() {"
                           "  class Counter {"
                           "    private value = 40;"
                           "    get() { return this.value + 2; }"
                           "  };"
                           "  return Counter;"
                           "};"
                           "CounterAlias = make_counter();"
                           "result = CounterAlias().get();";

      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check((toad_script_run(ctx_interp, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(42.0)) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for private static member access through class aliases") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "class Counter {"
                           "  static init(value) { Alias._seed = value; }"
                           "  static get() { return Alias._seed; }"
                           "  static _plus(delta) { return Alias._seed + delta; }"
                           "  static value(delta) { return Alias._plus(delta); }"
                           "};"
                           "Alias = Counter;"
                           "Counter.init(20);"
                           "result = Counter.get() + Counter.value(2);";

      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check((toad_script_run(ctx_interp, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(42.0)) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for static field shadowing and aliases") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "class Base {};"
                           "Base.value = 1;"
                           "class Child extends Base {};"
                           "Child.value = 20;"
                           "Alias = Child;"
                           "Alias.extra = 1;"
                           "result = Child.value * 2 + Base.value + Alias.extra;";

      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check((toad_script_run(ctx_interp, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(42.0)) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for static fields shared through class aliases") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "class Store {};"
                           "Alias = Store;"
                           "Alias.value = 42;"
                           "result = Store.value;";

      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check((toad_script_run(ctx_interp, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(42.0)) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for super static field reads") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "class Base {};"
                           "Base.value = 40;"
                           "class Child extends Base {"
                           "  static value() { return super.value + 2; }"
                           "};"
                           "result = Child.value();";

      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check((toad_script_run(ctx_interp, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(42.0)) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for super static field assignments") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "class Base {};"
                           "Base.value = 1;"
                           "class Child extends Base {"
                           "  static set(value) { super.value = value; }"
                           "};"
                           "Child.set(42);"
                           "result = Base.value;";

      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check((toad_script_run(ctx_interp, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(42.0)) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should reject missing parent static fields read through super in JIT") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "class Base {};"
                           "class Child extends Base {"
                           "  static value() { return super.missing; }"
                           "};"
                           "result = Child.value();";

      check((toad_script_run_jit(ctx, script)) == (-1));
      check(((int)toad_script_get_error_code(ctx)) == ((int)TOAD_SCRIPT_ERROR_RUNTIME));
      check_not_null(strstr(toad_script_get_error(ctx), "static field"));

      toad_script_free(ctx);
    }

    it("should reject direct abstract class instantiation in JIT") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "abstract class Shape { abstract area(); };"
                           "shape = Shape();"
                           "result = 0;";

      check((toad_script_run_jit(ctx, script)) == (-1));
      check(((int)toad_script_get_error_code(ctx)) == ((int)TOAD_SCRIPT_ERROR_RUNTIME));
      check_not_null(strstr(toad_script_get_error(ctx), "abstract"));

      toad_script_free(ctx);
    }

    it("should reject subclasses missing abstract method implementations in JIT") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "abstract class Shape { abstract area(); };"
                           "class Broken extends Shape {};"
                           "broken = Broken();"
                           "result = 0;";

      check((toad_script_run_jit(ctx, script)) == (-1));
      check(((int)toad_script_get_error_code(ctx)) == ((int)TOAD_SCRIPT_ERROR_RUNTIME));
      check_not_null(strstr(toad_script_get_error(ctx), "abstract"));

      toad_script_free(ctx);
    }

    it("should reject classes missing interface method implementations in JIT") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "interface Shape { area(); };"
                           "class Broken implements Shape {};"
                           "broken = Broken();"
                           "result = 0;";

      check((toad_script_run_jit(ctx, script)) == (-1));
      check(((int)toad_script_get_error_code(ctx)) == ((int)TOAD_SCRIPT_ERROR_RUNTIME));
      check_not_null(strstr(toad_script_get_error(ctx), "abstract"));

      toad_script_free(ctx);
    }

    it("should reject instance methods for static interface requirements in JIT") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "interface Factory { static make(); };"
                           "class Broken implements Factory { make() { return 1; } };"
                           "broken = Broken();"
                           "result = 0;";

      check((toad_script_run_jit(ctx, script)) == (-1));
      check(((int)toad_script_get_error_code(ctx)) == ((int)TOAD_SCRIPT_ERROR_RUNTIME));
      check_not_null(strstr(toad_script_get_error(ctx), "abstract"));

      toad_script_free(ctx);
    }

    it("should reject classes missing inherited interface methods in JIT") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "interface Shape { area(); };"
                           "interface ColoredShape extends Shape { label(); };"
                           "class Broken implements ColoredShape { label() { return 1; } };"
                           "broken = Broken();"
                           "result = 0;";

      check((toad_script_run_jit(ctx, script)) == (-1));
      check(((int)toad_script_get_error_code(ctx)) == ((int)TOAD_SCRIPT_ERROR_RUNTIME));
      check_not_null(strstr(toad_script_get_error(ctx), "abstract"));

      toad_script_free(ctx);
    }

    it("should reject classes with wrong typed interface method implementations in JIT") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "interface Shape { area(); };"
                           "interface ColoredShape extends Shape { color(); };"
                           "interface Handler { handle(x: Shape); };"
                           "class Broken implements Handler {"
                           "  handle(x: ColoredShape) { return 1; }"
                           "};"
                           "broken = Broken();"
                           "result = 0;";

      check((toad_script_run_jit(ctx, script)) == (-1));
      check(((int)toad_script_get_error_code(ctx)) == ((int)TOAD_SCRIPT_ERROR_RUNTIME));
      check_not_null(strstr(toad_script_get_error(ctx), "abstract"));

      toad_script_free(ctx);
    }

    it("should reject same-name wrong typed interface implementations in JIT") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "interface Shape { global_area(); };"
                           "function make_handler() {"
                           "  interface Shape { local_area(); };"
                           "  interface Handler { handle(x: Shape); };"
                           "  return Handler;"
                           "};"
                           "HandlerAlias = make_handler();"
                           "class Bad implements HandlerAlias {"
                           "  handle(x: Shape) { return 1; }"
                           "};"
                           "bad = Bad();"
                           "result = 0;";

      check((toad_script_run_jit(ctx, script)) == (-1));
      check(((int)toad_script_get_error_code(ctx)) == ((int)TOAD_SCRIPT_ERROR_RUNTIME));
      check_not_null(strstr(toad_script_get_error(ctx), "abstract"));

      toad_script_free(ctx);
    }

    it("should reject incomplete duplicate typed interface requirements in JIT") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "function make_left() {"
                           "  interface Shape { left(); };"
                           "  interface Handler { handle(x: Shape); };"
                           "  return map{ Shape: Shape, Handler: Handler };"
                           "};"
                           "function make_right() {"
                           "  interface Shape { right(); };"
                           "  interface Handler { handle(x: Shape); };"
                           "  return map{ Shape: Shape, Handler: Handler };"
                           "};"
                           "left = make_left();"
                           "right = make_right();"
                           "LeftHandler = left.Handler;"
                           "RightHandler = right.Handler;"
                           "LeftShape = left.Shape;"
                           "interface Both extends LeftHandler, RightHandler {};"
                           "class Bad implements Both {"
                           "  handle(x: LeftShape) { return 10; }"
                           "};"
                           "bad = Bad();"
                           "result = 0;";

      check((toad_script_run_jit(ctx, script)) == (-1));
      check(((int)toad_script_get_error_code(ctx)) == ((int)TOAD_SCRIPT_ERROR_RUNTIME));
      check_not_null(strstr(toad_script_get_error(ctx), "abstract"));

      toad_script_free(ctx);
    }

    it("should reject non-interface aliases in implements clauses in JIT") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "class NotInterface {};"
                           "Alias = NotInterface;"
                           "class Broken implements Alias {};"
                           "result = 0;";

      check((toad_script_run_jit(ctx, script)) == (-1));
      check(((int)toad_script_get_error_code(ctx)) == ((int)TOAD_SCRIPT_ERROR_RUNTIME));
      check_not_null(strstr(toad_script_get_error(ctx), "not an interface"));

      toad_script_free(ctx);
    }

    it("should reject abstract method implementations with the wrong arity in JIT") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "abstract class Shape { abstract area(scale); };"
                           "class Broken extends Shape { area() { return 1; } };"
                           "broken = Broken();"
                           "result = 0;";

      check((toad_script_run_jit(ctx, script)) == (-1));
      check(((int)toad_script_get_error_code(ctx)) == ((int)TOAD_SCRIPT_ERROR_RUNTIME));
      check_not_null(strstr(toad_script_get_error(ctx), "abstract"));

      toad_script_free(ctx);
    }

    it("should reject wrong keyword typed abstract method implementations in JIT") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "abstract class Handler { abstract accept(x: map); };"
                           "class Broken extends Handler { accept(x: null) { return 1; } };"
                           "broken = Broken();"
                           "result = 0;";

      check((toad_script_run_jit(ctx, script)) == (-1));
      check(((int)toad_script_get_error_code(ctx)) == ((int)TOAD_SCRIPT_ERROR_RUNTIME));
      check_not_null(strstr(toad_script_get_error(ctx), "abstract"));

      toad_script_free(ctx);
    }

    it("should reject unknown parent classes in JIT") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "class Child extends MissingParent {};"
                           "result = 0;";

      check((toad_script_run_jit(ctx, script)) == (-1));
      check(((int)toad_script_get_error_code(ctx)) == ((int)TOAD_SCRIPT_ERROR_RUNTIME));
      check_not_null(strstr(toad_script_get_error(ctx), "Undefined parent class"));

      toad_script_free(ctx);
    }

    it("should reject overwritten class variables in extends clauses in JIT") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "class Base { value() { return 1; } };"
                           "var Base = 2;"
                           "class Child extends Base {};"
                           "result = 0;";

      check((toad_script_run_jit(ctx, script)) == (-1));
      check(((int)toad_script_get_error_code(ctx)) == ((int)TOAD_SCRIPT_ERROR_RUNTIME));
      check_not_null(strstr(toad_script_get_error(ctx), "Undefined parent class"));

      toad_script_free(ctx);
    }

    it("should reject this inside static methods in JIT") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "class Counter { static value() { return this; } };"
                           "result = Counter.value();";

      check((toad_script_run_jit(ctx, script)) == (-1));
      check(((int)toad_script_get_error_code(ctx)) == ((int)TOAD_SCRIPT_ERROR_RUNTIME));
      check_not_null(strstr(toad_script_get_error(ctx), "this"));

      toad_script_free(ctx);
    }

    it("should reject this outside instance methods") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "result = this;";

      check((toad_script_run_jit(ctx, script)) == (-1));
      check(((int)toad_script_get_error_code(ctx)) == ((int)TOAD_SCRIPT_ERROR_RUNTIME));

      toad_script_free(ctx);
    }

    it("should reject invalid super calls in JIT") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "class Base { value() { return super.value(); } };"
                           "base = Base();"
                           "result = base.value();";

      check((toad_script_run_jit(ctx, script)) == (-1));
      check(((int)toad_script_get_error_code(ctx)) == ((int)TOAD_SCRIPT_ERROR_RUNTIME));
      check_not_null(strstr(toad_script_get_error(ctx), "no parent"));

      toad_script_free(ctx);
    }

    it("should reject super constructor calls outside constructors in JIT") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "class Base { constructor(value) { this.value = value; } };"
                           "class Child extends Base {"
                           "  value() { super(42); return this.value; }"
                           "};"
                           "child = Child();"
                           "result = child.value();";

      check((toad_script_run_jit(ctx, script)) == (-1));
      check(((int)toad_script_get_error_code(ctx)) == ((int)TOAD_SCRIPT_ERROR_RUNTIME));
      check_not_null(strstr(toad_script_get_error(ctx), "constructors"));

      toad_script_free(ctx);
    }

    it("should reject missing parent methods called through super in JIT") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "class Base {};"
                           "class Child extends Base {"
                           "  value() { return super.missing(); }"
                           "};"
                           "child = Child();"
                           "result = child.value();";

      check((toad_script_run_jit(ctx, script)) == (-1));
      check(((int)toad_script_get_error_code(ctx)) == ((int)TOAD_SCRIPT_ERROR_RUNTIME));
      check_not_null(strstr(toad_script_get_error(ctx), "no method"));

      toad_script_free(ctx);
    }

    it("should reject captured this inside static methods in JIT") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "class Maker {"
                           "  make() {"
                           "    class Counter { static value() { return this; } };"
                           "    return Counter;"
                           "  }"
                           "};"
                           "CounterClass = Maker().make();"
                           "result = CounterClass.value();";

      check((toad_script_run_jit(ctx, script)) == (-1));
      check(((int)toad_script_get_error_code(ctx)) == ((int)TOAD_SCRIPT_ERROR_RUNTIME));
      check_not_null(strstr(toad_script_get_error(ctx), "this"));

      toad_script_free(ctx);
    }

    it("should reject unknown classes in new expressions in JIT") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "missing = new MissingClass();"
                           "result = 0;";

      check((toad_script_run_jit(ctx, script)) == (-1));
      check(((int)toad_script_get_error_code(ctx)) == ((int)TOAD_SCRIPT_ERROR_RUNTIME));
      check_not_null(strstr(toad_script_get_error(ctx), "Undefined class"));

      toad_script_free(ctx);
    }

    it("should reject external private instance field access in JIT") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "class Counter {"
                           "  constructor(value) { this._value = value; }"
                           "};"
                           "c = Counter(1);"
                           "result = c._value;";

      check((toad_script_run_jit(ctx, script)) == (-1));
      check(((int)toad_script_get_error_code(ctx)) == ((int)TOAD_SCRIPT_ERROR_RUNTIME));
      check_not_null(strstr(toad_script_get_error(ctx), "Private"));

      toad_script_free(ctx);
    }

    it("should reject external declared private instance field access in JIT") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "class Counter { private value = 1; };"
                           "c = Counter();"
                           "result = c.value;";

      check((toad_script_run_jit(ctx, script)) == (-1));
      check(((int)toad_script_get_error_code(ctx)) == ((int)TOAD_SCRIPT_ERROR_RUNTIME));
      check_not_null(strstr(toad_script_get_error(ctx), "Private field"));

      toad_script_free(ctx);
    }

    it("should reject external declared protected static field access in JIT") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "class Counter { protected static value = 1; };"
                           "result = Counter.value;";

      check((toad_script_run_jit(ctx, script)) == (-1));
      check(((int)toad_script_get_error_code(ctx)) == ((int)TOAD_SCRIPT_ERROR_RUNTIME));
      check_not_null(strstr(toad_script_get_error(ctx), "Protected field"));

      toad_script_free(ctx);
    }

    it("should reject external private instance method calls in JIT") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "class Counter {"
                           "  _value() { return 1; }"
                           "};"
                           "c = Counter();"
                           "result = c._value();";

      check((toad_script_run_jit(ctx, script)) == (-1));
      check(((int)toad_script_get_error_code(ctx)) == ((int)TOAD_SCRIPT_ERROR_RUNTIME));
      check_not_null(strstr(toad_script_get_error(ctx), "Private"));

      toad_script_free(ctx);
    }

    it("should reject external private instance field assignment in JIT") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "class Counter {"
                           "  constructor(value) { this._value = value; }"
                           "};"
                           "c = Counter(1);"
                           "c._value = 2;"
                           "result = 0;";

      check((toad_script_run_jit(ctx, script)) == (-1));
      check(((int)toad_script_get_error_code(ctx)) == ((int)TOAD_SCRIPT_ERROR_RUNTIME));
      check_not_null(strstr(toad_script_get_error(ctx), "Private"));

      toad_script_free(ctx);
    }

    it("should reject external private static field access in JIT") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "class Counter { static init() { Counter._value = 1; } };"
                           "Counter.init();"
                           "result = Counter._value;";

      check((toad_script_run_jit(ctx, script)) == (-1));
      check(((int)toad_script_get_error_code(ctx)) == ((int)TOAD_SCRIPT_ERROR_RUNTIME));
      check_not_null(strstr(toad_script_get_error(ctx), "Private"));

      toad_script_free(ctx);
    }

    it("should reject external private static field access through aliases in JIT") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "class Counter { static init() { Counter._value = 1; } };"
                           "Alias = Counter;"
                           "Counter.init();"
                           "result = Alias._value;";

      check((toad_script_run_jit(ctx, script)) == (-1));
      check(((int)toad_script_get_error_code(ctx)) == ((int)TOAD_SCRIPT_ERROR_RUNTIME));
      check_not_null(strstr(toad_script_get_error(ctx), "Private"));

      toad_script_free(ctx);
    }

    it("should reject external private static assignment in JIT") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "class Counter {};"
                           "Counter._value = 1;"
                           "result = 0;";

      check((toad_script_run_jit(ctx, script)) == (-1));
      check(((int)toad_script_get_error_code(ctx)) == ((int)TOAD_SCRIPT_ERROR_RUNTIME));
      check_not_null(strstr(toad_script_get_error(ctx), "Private"));

      toad_script_free(ctx);
    }

    it("should reject non-variable member assignment receivers") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "class Box {"
                           "  constructor(value) { this.value = value; }"
                           "};"
                           "class Maker {"
                           "  make() { return Box(1); }"
                           "};"
                           "Maker().make().value = 42;"
                           "result = 0;";

      check((toad_script_run_jit(ctx, script)) == (-1));
      check(((int)toad_script_get_error_code(ctx)) == ((int)TOAD_SCRIPT_ERROR_RUNTIME));

      toad_script_free(ctx);
    }

    it("should reject external private static method calls in JIT") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "class Counter { static _value() { return 1; } };"
                           "result = Counter._value();";

      check((toad_script_run_jit(ctx, script)) == (-1));
      check(((int)toad_script_get_error_code(ctx)) == ((int)TOAD_SCRIPT_ERROR_RUNTIME));
      check_not_null(strstr(toad_script_get_error(ctx), "Private"));

      toad_script_free(ctx);
    }

    it("should match interpreter for declared private methods") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "class Counter {"
                           "  private value() { return 42; }"
                           "  get() { return this.value(); }"
                           "};"
                           "result = Counter().get();";

      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check((toad_script_run(ctx_interp, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(42.0)) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for private overloaded methods by keyword type") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "class Counter {"
                           "  private value(x: map) { return 40; }"
                           "  private value(x: null) { return 2; }"
                           "  get() { return this.value(map {x: 1}) + this.value(null); }"
                           "};"
                           "result = Counter().get();";

      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check((toad_script_run(ctx_interp, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(42.0)) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should reject external declared private methods in JIT") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "class Counter { private value() { return 1; } };"
                           "result = Counter().value();";

      check((toad_script_run_jit(ctx, script)) == (-1));
      check(((int)toad_script_get_error_code(ctx)) == ((int)TOAD_SCRIPT_ERROR_RUNTIME));
      check_not_null(strstr(toad_script_get_error(ctx), "not accessible"));

      toad_script_free(ctx);
    }

    it("should reject external private overloaded methods selected by keyword type in JIT") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "class Counter { private value(x: map) { return 1; } };"
                           "result = Counter().value(map {x: 1});";

      check((toad_script_run_jit(ctx, script)) == (-1));
      check(((int)toad_script_get_error_code(ctx)) == ((int)TOAD_SCRIPT_ERROR_RUNTIME));
      check_not_null(strstr(toad_script_get_error(ctx), "not accessible"));

      toad_script_free(ctx);
    }

    it("should match interpreter for declared protected methods") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "class Base { protected value() { return 40; } };"
                           "class Child extends Base { get() { return super.value() + 2; } };"
                           "result = Child().get();";

      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check((toad_script_run(ctx_interp, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(42.0)) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for protected overloaded methods by keyword type") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "class Base {"
                           "  protected value(x: map) { return 40; }"
                           "  protected value(x: null) { return 1; }"
                           "};"
                           "class Child extends Base {"
                           "  get() { return super.value(map {x: 1}) + super.value(null) + 1; }"
                           "};"
                           "result = Child().get();";

      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check((toad_script_run(ctx_interp, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(42.0)) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should reject external declared protected methods in JIT") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "class Base { protected value() { return 1; } };"
                           "result = Base().value();";

      check((toad_script_run_jit(ctx, script)) == (-1));
      check(((int)toad_script_get_error_code(ctx)) == ((int)TOAD_SCRIPT_ERROR_RUNTIME));
      check_not_null(strstr(toad_script_get_error(ctx), "not accessible"));

      toad_script_free(ctx);
    }

    it("should match interpreter for declared private static methods") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "class Counter {"
                           "  private static value() { return 40; }"
                           "  static get() { return Counter.value() + 2; }"
                           "};"
                           "result = Counter.get();";

      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check((toad_script_run(ctx_interp, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(42.0)) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for private static overloaded methods by keyword type") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "class Counter {"
                           "  private static value(x: map) { return 40; }"
                           "  private static value(x: null) { return 2; }"
                           "  static get() { return Counter.value(map {x: 1}) + Counter.value(null); }"
                           "};"
                           "result = Counter.get();";

      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check((toad_script_run(ctx_interp, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(42.0)) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should reject external declared private static methods in JIT") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "class Counter { private static value() { return 1; } };"
                           "result = Counter.value();";

      check((toad_script_run_jit(ctx, script)) == (-1));
      check(((int)toad_script_get_error_code(ctx)) == ((int)TOAD_SCRIPT_ERROR_RUNTIME));
      check_not_null(strstr(toad_script_get_error(ctx), "not accessible"));

      toad_script_free(ctx);
    }

    it("should reject external private static overloaded methods selected by keyword type in JIT") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "class Counter { private static value(x: map) { return 1; } };"
                           "result = Counter.value(map {x: 1});";

      check((toad_script_run_jit(ctx, script)) == (-1));
      check(((int)toad_script_get_error_code(ctx)) == ((int)TOAD_SCRIPT_ERROR_RUNTIME));
      check_not_null(strstr(toad_script_get_error(ctx), "not accessible"));

      toad_script_free(ctx);
    }

    it("should match interpreter for declared protected static methods") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "class Base { protected static value() { return 40; } };"
                           "class Child extends Base { static get() { return super.value() + 2; } };"
                           "result = Child.get();";

      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check((toad_script_run(ctx_interp, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(42.0)) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should match interpreter for protected static overloaded methods by keyword type") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "class Base {"
                           "  protected static value(x: map) { return 40; }"
                           "  protected static value(x: null) { return 1; }"
                           "};"
                           "class Child extends Base {"
                           "  static get() { return super.value(map {x: 1}) + super.value(null) + 1; }"
                           "};"
                           "result = Child.get();";

      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check((toad_script_run(ctx_interp, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(toad_script_get_num(ctx_interp, "result"))) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(42.0)) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should reject external declared protected static methods in JIT") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "class Base { protected static value() { return 1; } };"
                           "result = Base.value();";

      check((toad_script_run_jit(ctx, script)) == (-1));
      check(((int)toad_script_get_error_code(ctx)) == ((int)TOAD_SCRIPT_ERROR_RUNTIME));
      check_not_null(strstr(toad_script_get_error(ctx), "not accessible"));

      toad_script_free(ctx);
    }

    it("should reject external protected static overloaded methods selected by keyword type in JIT") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "class Base { protected static value(x: map) { return 1; } };"
                           "result = Base.value(map {x: 1});";

      check((toad_script_run_jit(ctx, script)) == (-1));
      check(((int)toad_script_get_error_code(ctx)) == ((int)TOAD_SCRIPT_ERROR_RUNTIME));
      check_not_null(strstr(toad_script_get_error(ctx), "not accessible"));

      toad_script_free(ctx);
    }

    it("should retain observer identity in instance-owned lists") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script =
          "interface Observer { update(value); };"
          "class Subject {"
          "  observers = list();"
          "  constructor() { this.observers = list(); }"
          "  attach(observer: Observer) {"
          "    var updated = this.observers;"
          "    updated.push(observer);"
          "    this.observers = updated;"
          "  }"
          "  notify(value) {"
          "    for (var i = 0; i < this.observers.length(); i += 1) {"
          "      this.observers[i].update(value);"
          "    }"
          "  }"
          "};"
          "class Counter implements Observer {"
          "  value = 0;"
          "  update(value) { this.value = value + 1; }"
          "};"
          "subject = Subject();"
          "counter = Counter();"
          "subject.attach(counter);"
          "subject.notify(41);"
          "result = counter.value;";

      check((toad_script_run(ctx_interp, script)) == (0));
      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_interp, "result")) - (double)(42.0)) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(42.0)) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should preserve instance arguments stored by constructors") {
      toad_script_ctx_t *ctx_interp = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      toad_script_ctx_t *ctx_jit = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script =
          "class Counter {"
          "  value = 0;"
          "  update(value) { this.value = value + 1; }"
          "};"
          "class Command {"
          "  observer = null;"
          "  constructor(observer) { this.observer = observer; }"
          "  execute(value) { this.observer.update(value); }"
          "};"
          "counter = Counter();"
          "command = Command(counter);"
          "command.execute(41);"
          "result = counter.value;";

      check((toad_script_run(ctx_interp, script)) == (0));
      check((toad_script_run_jit(ctx_jit, script)) == (0));
      check(fabs((double)(toad_script_get_num(ctx_interp, "result")) - (double)(42.0)) <= (double)(EPS));
      check(fabs((double)(toad_script_get_num(ctx_jit, "result")) - (double)(42.0)) <= (double)(EPS));

      toad_script_free(ctx_interp);
      toad_script_free(ctx_jit);
    }

    it("should reject missing instance methods in JIT") {
      toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
      const char *script = "class Counter {};"
                           "c = Counter();"
                           "result = c.missing();";

      check((toad_script_run_jit(ctx, script)) == (-1));
      check(((int)toad_script_get_error_code(ctx)) == ((int)TOAD_SCRIPT_ERROR_RUNTIME));
      check_not_null(strstr(toad_script_get_error(ctx), "no method"));

      toad_script_free(ctx);
    }
  }

  /* ===== Phase 6: Constant declaration tests ===== */

}
