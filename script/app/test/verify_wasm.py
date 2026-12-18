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
    assert.equal(f.math_ops(5, 2), 26);
    assert.equal(f.math_ops(1, Infinity), 2);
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
            (b"import(\"net\");", b"module scope"),
            (b"function value() { return \"text\"; }", b"unsupported numeric expression"),
            (b"function value() { return missing; }", b"initialized numeric local"),
            (b"function f(x) { return f(x); }", b"earlier numeric function"),
            (b"function f(x = 2.0) { return x; }", b"plain numeric parameter"),
            (b"function f(x) { if (x) { var y = 2.0; } return y; }", b"outer function body"),
            (b"function f() { return ;", b"Toad: "),
            (b"function f() { return 1.0; }\0garbage", b"embedded NUL"),
        ]:
            source.write_bytes(invalid)
            result = subprocess.run([cli, "--emit-c", "--file", str(source)], capture_output=True)
            if result.returncode != 1 or result.stdout or error not in result.stderr:
                raise AssertionError((invalid, result))


if __name__ == "__main__":
    main(sys.argv[1], Path(sys.argv[2]))
