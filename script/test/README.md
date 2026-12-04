# Toad 测试套件

本目录包含 Toad 的完整测试套件，包括单元测试、集成测试、性能基准测试和 JIT 测试。

---

## 测试文件

| 文件 | 描述 | 类型 |
|------|------|------|
| `test_script_basics.c` | 基础语言与运行时测试 | 集成测试 |
| `test_script_quant.c` | 量化相关内置能力测试 | 集成测试 |
| `test_script_scientific.c` | 科学计算、模板与 regex 测试 | 集成测试 |
| `test_script_io.c` | IO 与插件相关测试 | 集成测试 |
| `test_script_mir_core.c` | JIT 核心路径测试 | 单元测试 |
| `test_script_mir_oop.c` | JIT OOP 路径测试 | 单元测试 |
| `test_script_mir_advanced.c` | JIT 高级语义测试 | 单元测试 |
| `bench_script.c` | 解释器性能基准 | 性能测试 |
| `bench_script_mir.c` | JIT 性能基准 | 性能测试 |

---

## 构建与运行测试

从仓库根目录运行 Slate。测试入口构建选中的目标并传入已注册的参数。
先按[仓库说明](../../README.md#build-and-test)恢复所选工具链的依赖。

```sh
slate test --preset tests
slate test --preset tests --list
slate test --preset tests --filter test_script_mir_
slate test --preset tests --filter test_script_scientific
slate build --preset tests --targets test_script_scientific test_script_mir_core
```

MSVC 使用 `tests-msvc`。需要调试符号时使用 `debug-tests` 或
`debug-tests-msvc`。`--filter` 按测试名称子串匹配。

---

## 性能基准测试

### 运行 JIT 性能基准

```sh
slate test --preset benchmarks --label benchmark
slate test --preset benchmarks --label benchmark --filter bench_script_mir
```

MSVC 使用 `benchmarks-msvc`。输出分别列出解释器、缓存命中时的
`run_jit`、预编译函数执行和单次编译耗时。

```
Toad JIT Performance Benchmarks
======================================

=== Pure Loop (100k iterations) ===
Script: sum = 0; for (i = 0; i < 100000; i += 1) { sum += i; }
Iterations: 100 (warmup: 10)

Results:
  Interpreter:      3421.567 ms total, 34.215670 ms/iter
  JIT run_jit warm:  245.123 ms total, 2.451230 ms/iter, speedup 13.96x
  Result:      4999950000.00 (verified)

=== Math Functions (sin, 10k iterations) ===
...
```

### 解读基准结果

- **Speedup < 5x**: 可能使用了不适合 JIT 的脚本，或编译开销过大
- **Speedup 10-15x**: 正常范围，符合预期
- **Speedup > 20x**: 优秀，纯 JIT 路径无回退

## 内存泄漏检测

### 使用 Valgrind（Linux）

```sh
slate build --preset debug-tests --target test_script_mir_core --build-dir build/mir-debug
valgrind --leak-check=full --show-leak-kinds=all build/mir-debug/bin/test_script_mir_core
```

### 使用 AddressSanitizer

Linux 使用 Clang 和项目自带的 `asan-tests` preset。

```sh
slate test --preset asan-tests --compiler clang --filter test_script_worker_pool
```

Windows 使用 LLVM-MinGW，并在运行 Slate 前将 `LLVM_MINGW_ROOT` 的 `bin`
目录加入当前进程的 PATH，以便加载 AddressSanitizer DLL。

```powershell
$env:Path = "$env:LLVM_MINGW_ROOT/bin;$env:Path"
slate test --preset asan-tests --filter test_script_worker_pool
```

---

## 性能分析

### 使用 perf（Linux）

```sh
slate build --preset benchmarks --target bench_script_mir --build-dir build/mir-benchmarks
perf record -g build/mir-benchmarks/bin/bench_script_mir
perf report
```

### 使用 Instruments（macOS）

```sh
slate build --preset benchmarks --target bench_script_mir --build-dir build/mir-benchmarks
instruments -t "Time Profiler" build/mir-benchmarks/bin/bench_script_mir
```

### 使用 Visual Studio Profiler（Windows）

先运行 `slate build --preset benchmarks-msvc --target bench_script_mir --build-dir build/mir-benchmarks`。
在 Visual Studio 性能分析器中选择 `build/mir-benchmarks/bin/bench_script_mir.exe`
并启用 CPU 使用率采样。

---

## 持续集成

原生平台在 SDK 发布流程中运行完整的 `tests` preset。平台矩阵和依赖恢复命令见
[发布工作流](../../.github/workflows/native-sdk-release.yml)。

---

## 故障排查

### 测试失败

**问题**: `test_script_mir_core` 失败
**解决方案**:
1. 用 `slate gen --preset tests --explain test_script_mir_core` 核对 MIR 依赖
2. 检查平台支持：MIR 仅支持 x86_64/aarch64/ppc64le/s390x/riscv64
3. 使用 `slate test --preset tests --filter test_script_mir_core` 查看失败用例

**问题**: 性能基准显示 JIT 比解释器慢
**解决方案**:
1. 检查是否首次运行（包含编译时间）
2. 增加迭代次数以摊销编译开销
3. 检查脚本是否包含 JIT 不支持特性（使用 MIR 拆分测试验证）

**问题**: 内存泄漏
**解决方案**:
1. 使用 Valgrind 定位泄漏点
2. 检查 `toad_script_free()` 是否正确调用
3. 检查 MIR 上下文是否正确清理

---

## 添加新测试

### 添加 JIT 测试

1. 按范围编辑 `test_script_mir_core.c`、`test_script_mir_oop.c` 或 `test_script_mir_advanced.c`
2. 添加新的 `it()` 块：
   ```c
   it("should handle new feature") {
     check(toad_script_run_jit(ctx, "x = 42;") == 0);
     check(fabs(toad_script_get_num(ctx, "x") - 42.0) <= EPS);
   }
   ```
3. 重新编译并运行

### 添加性能基准

1. 编辑 `bench_script_mir.c`
2. 添加新的 `benchmark_t` 条目：
   ```c
   {.name = "New Benchmark",
    .script = "sum = 0; for (i = 0; i < 1000; i += 1) { sum += i; }",
    .iterations = 100,
    .warmup = 10},
   ```
3. 重新编译并运行

---

## 参考资料

- [Toad JIT 指南](../../docs/jit-guide.md)
- [Toad API 参考](../../docs/api-reference.md)
- [MIR 项目](https://github.com/vnmakarov/mir)
- [TinyTest 文档](https://github.com/codeplea/tinytest)

---

**最后更新**: 2026-05-19
**维护者**: Toad 开发团队
