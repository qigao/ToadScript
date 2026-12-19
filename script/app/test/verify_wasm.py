"""Exercise Toad AST -> C -> Wasm through the CLI."""

from pathlib import Path
import subprocess
import sys
from tempfile import TemporaryDirectory


NUMERIC_CASES = """
function math_ops(x, y) { return (x ^ y) + (x % y); }
function compare(x, y) {
    if (x < y && x != 0.0) { return 1.0; }
    return 0.0;
}
function loops(n) {
    var i = 0.0;
    var total = 0.0;
    for (i = 0.0; i < n; i += 1.0) {
        if (i == 2.0) { continue; }
        if (i == 5.0) { break; }
        total += i;
    }
    do { total -= 1.0; } while (total > 7.0);
    return total;
}
function grouped(n) {
    var i = 0.0, j = 0.0, total = 0.0;
    for (i = 1.0, j = 2.0; i <= n; i += 1.0, j += 2.0) {
        if (i == 2.0) continue;
        total += i + j;
    }
    return total;
}
function typed(x:number, y:number):number {
    const scale:number = 2.0;
    let total:number = x;
    if (y !== 0.0) total += y;
    if (total === 21.0) return total * scale;
    return total;
}
function inferred(x:[number] extends [infer U]?U:never):number { return x + 2.0; }
function tagged(x:'id:42' extends `id:${infer K}`?number:never):number { return x + 2.0; }
function powers(x) { x **= 2.0; x %= 10.0; return x ** 2.0; }
function negative_zero() { return -0.0; }
function precision() { return 1.0000000000000002; }
function memory(_t0, ctx) { return _t0 + ctx; }
"""

CHECK_WASM = """
const assert = require('node:assert/strict');
const fs = require('node:fs');
const bytes = fs.readFileSync(process.argv[1]);
(async () => {
    const { module, instance } = await WebAssembly.instantiate(bytes, {
        toad_math: { pow: Math.pow, fmod: (x, y) => x % y }
    });
    const f = instance.exports;
    assert.equal(f.square(2.5), 6.25);
    assert.equal(f.sum_squares(4), 30);
    assert.equal(f.sum_squares(NaN), 0);
    assert.equal(f.compare(1, 2), 1);
    assert.equal(f.compare(NaN, 2), 0);
    assert.equal(f.compare(0, 2), 0);
    assert.equal(f.loops(8), 7);
    assert.equal(f.grouped(3), 12);
    assert.equal(f.math_ops(5, 2), 26);
    assert.equal(f.math_ops(1, Infinity), 2);
    assert.equal(f.typed(20, 1), 42);
    assert.equal(f.typed(17, 0), 17);
    assert.equal(f.inferred(40), 42);
    assert.equal(f.tagged(40), 42);
    assert.equal(f.powers(7), 81);
    assert.equal(f.negative_zero(), -0);
    assert.equal(f.precision(), 1.0000000000000002);
    assert.equal(f.memory(20, 22), 42);
    assert.deepEqual(WebAssembly.Module.imports(module).map(({module, name}) =>
        module + '.' + name).sort(), ['toad_math.fmod', 'toad_math.pow']);
})().catch(error => {
    console.error(error);
    process.exitCode = 1;
});
"""


def main(cli: str, example: Path) -> None:
    with TemporaryDirectory() as directory:
        root = Path(directory)
        source = root / "numeric.toad"
        c_file = root / "numeric.c"
        wasm = root / "numeric.wasm"
        source.write_text(example.read_text(encoding="utf-8") + NUMERIC_CASES, encoding="utf-8")
        with c_file.open("wb") as output:
            subprocess.run([cli, "--emit-c", "--file", str(source)], stdout=output, check=True)
        subprocess.run(["slate", "exec", "wasm-cc", "--", str(c_file), "-o", str(wasm)], check=True)
        subprocess.run(["node", "-e", CHECK_WASM, str(wasm)], check=True, timeout=15)

        for invalid, error in [
            (b"async function* f() { yield 42; }", b"module scope"),
            (b"function f() { for await (let x of [1]) {} return 0; }", b"unsupported numeric expression"),
            (b"function f(x){outer:while(x){while(x){break outer;}}return 0;}", b"labelled jumps"),
            (b"function f(x){outer:while(x){while(x){continue outer;}}return 0;}", b"labelled jumps"),
            (b"function f(x) { x ||= 42; return x; }", b"conditional assignment"),
            (b"function f(x) { return x as number; }", b"unsupported numeric expression"),
            (b"function f(x) { return x!; }", b"unsupported numeric expression"),
            (b"function f(x) { return x satisfies number; }", b"unsupported numeric expression"),
            (b"function f() { return 1 as const; }", b"unsupported numeric expression"),
            (b"declare function external(x:number):number; function f(){return external(1);}", b"module scope"),
            (b"const enum Code { Answer=42 } function f() { return Code.Answer; }", b"module scope"),
            (b"enum Code { Answer=42 } function f() { return Code.Answer; }", b"module scope"),
            (b"interface Box<T> { value:T } function f() { return 0; }", b"module scope"),
            (b"class Box<T> { constructor(public x:T){} } function f(){return 0;}", b"module scope"),
            (b"class C { id<T>(x:T):T{return x;} } function f(){return 0;}", b"module scope"),
            (b"function f(x:Record<string,number>) { return 0; }", b"numeric parameter"),
            (b"function f(x:<T>(v:T)=>T) { return 0; }", b"numeric parameter"),
            (b"function f(x:`id:${number}`) { return 0; }", b"numeric parameter"),
            (b"import(\"net\");", b"module scope"),
            (b"function value() { return \"text\"; }", b"unsupported numeric expression"),
            (b"function value() { return missing; }", b"initialized numeric local"),
            (b"function f(x) { return f(x); }", b"earlier numeric function"),
            (b"function f(x = 2.0) { return x; }", b"plain numeric parameter"),
            (b"function f(x) { if (x) { var y = 2.0; } return y; }", b"outer function body"),
            (b"function f(x:string) { return x; }", b"numeric parameter"),
            (b"function f(x?):number { return 1.0; }", b"numeric parameter"),
            (b"function f(x):asserts x is number { return; }", b"numeric result"),
            (b"function f(x):asserts x { return; }", b"numeric result"),
            (b"function f(x):string { return x; }", b"numeric result"),
            (b"function f(x:number):x is number { return true; }", b"numeric result"),
            (b"function f(x) { let []=x; return 0; }", b"unsupported numeric expression"),
            (b"function f<T>(x:T):T { return x; }", b"generic"),
            (b"function f(x:{a:number}&{b:number}) { return 0; }", b"numeric parameter"),
            (b"function f(x:[string,...number[]]) { return 0; }", b"numeric parameter"),
            (b"function f(x:{[P in 'a'|'b']:number}) { return 0; }", b"numeric parameter"),
            (b"function f(x:{[k:string]:number}) { return 0; }", b"numeric parameter"),
            (b"function f(x:1 extends number?string:number) { return 0; }", b"numeric parameter"),
            (b"function f(x:{[K in 'a' as 'b']:number}) { return 0; }", b"numeric parameter"),
            (b"function f(x:[string] extends [infer U]?U:never) { return 0; }", b"numeric parameter"),
            (b"function f(x:Parameters<(n:number)=>number>) { return 0; }", b"numeric parameter"),
            (b"function f<T=number>(x:T):T { return x; }", b"generic"),
            (b"function f(x) { const y=1.0; y=2.0; return y; }", b"constant"),
            (b"function f(x) { if (x) { let x=1.0; } return x; }", b"outer function body"),
            (b"function f() { return ;", b"Toad: "),
            (b"function f() { return 1.0; }\0garbage", b"embedded NUL"),
        ]:
            source.write_bytes(invalid)
            result = subprocess.run([cli, "--emit-c", "--file", str(source)], capture_output=True)
            if result.returncode != 1 or result.stdout or error not in result.stderr:
                raise AssertionError((invalid, result))


if __name__ == "__main__":
    main(sys.argv[1], Path(sys.argv[2]))
