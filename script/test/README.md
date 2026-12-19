# Toad 测试套件

本目录包含 Toad 的完整测试套件，包括单元测试、集成测试、AST 运行时测试和性能基准。

---

## 测试文件

| 文件 | 描述 | 类型 |
|------|------|------|
| `test_script_basics.c` | 基础语言与运行时测试 | 集成测试 |
| `test_script_quant.c` | 量化相关内置能力测试 | 集成测试 |
| `test_script_scientific.c` | 科学计算、模板与 regex 测试 | 集成测试 |
| `test_script_io.c` | IO 与插件相关测试 | 集成测试 |
| `test_script_ast.c` | 词法作用域、类型、迭代、集合、生命周期和重复执行 | 集成测试 |
| `test_script_ast_core.c` | AST 核心路径测试 | 单元测试 |
| `test_script_ast_oop.c` | AST OOP 路径测试 | 单元测试 |
| `test_script_ast_advanced.c` | AST 高级语义测试 | 单元测试 |
| `bench_script.c` | AST 生命周期与执行性能基准 | 性能测试 |
| `bench_script_ast.c` | AST 执行入口基准 | 性能测试 |

---

## 构建与运行测试

从仓库根目录运行 Slate。测试入口构建选中的目标并传入已注册的参数。
先按[仓库说明](../../README.md#build-and-test)恢复所选工具链的依赖。

```sh
slate test --preset tests
slate test --preset tests --list
slate test --preset tests --filter test_script_ast
slate test --preset tests --filter test_script_scientific
slate build --preset tests --targets test_script_scientific test_script_ast_core
```

MSVC 使用 `tests-msvc`。需要调试符号时使用 `debug-tests` 或
`debug-tests-msvc`。`--filter` 按测试名称子串匹配。

---

## 性能基准测试

### 运行 AST 执行入口基准

```sh
slate test --preset benchmarks --label benchmark
slate test --preset benchmarks --label benchmark --filter bench_script_ast
```

MSVC 使用 `benchmarks-msvc`。`bench_script_ast` 对 48 个工作负载分别在独立上下文中轮换四个入口。
`run` 使用重复源码，`run_jit` 使用 AST 缓存，内部 `exec_ast` 执行预备程序，
公开 `exec` 执行宿主持有的编译计划。单独在新上下文里测量 `compile_ast`，
计时不含上下文创建、输入绑定和释放。

每一项都设置独立的 `expected` 参考值。预热后和每个计时批次结束后核对结果。
预热结束和计时结束时还要检查任务数和任务字节均为零。
错误返回、非有限数值、错误结果或未回收的任务会使基准失败。延迟分位数以每批次的单次平均值为样本，
当批量大于 1 时不能把它当成逐次调用的尾延迟。`warm` 与 `end` 对比
`context_bytes`。`peak` 还包括任务和临时空间的采样值。比较不同构建时需固定
工作负载、编译器和机器负载，保留完整的多轮数据。

`Getter and Setter Updates` 对一个私有字段执行 1,000 次属性自增，
`Indexed Updates` 对 4 个数组元素轮流执行 10,000 次复合赋值。
每一批都检查最终值。`test_script_ast` 还用同一编译计划预热 16 次，
再执行 4,096 次带 getter、迭代、排序和异常的脚本，比较上下文保留字节数。

`test_script_ast` 还会连续 1,024 次丢弃停在表达式和写入路径中的生成器，
比较保留空间，并检查另一个实例是否能继续执行。
`Generic Method` 对同一个泛型实例调用 1,000 次方法，参考结果为 499,500。
`Generic Factory` 通过泛型函数创建 100 个实例并读取字段，参考结果为 4,950。
`Generator Expressions` 把 1,000 个暂停点的值依次送回复合赋值，参考结果为 499,500。
`Async Generator` 逐项等待 64 个值，`Batched Async Generator` 每批排队 8 个请求并用
`Promise.all` 收集。两者都消费结束标记，独立参考值均为 `63 × 64 / 2 = 2016`。
`Type Operators Pipeline` 覆盖默认类型参数、分布式条件、映射类型和变长参数元组，
参考结果为 42。比较类型检查成本时应查看冷编译数据，预备程序已完成类型检查。

`Generic Key Projection` 从记录读取 1,000 次 `T[K]`，期望值为 42,000。
`Generic Callback Pipeline` 筛出 0 到 127 内的偶数并提取字段，期望值为
`2 × (0 + … + 63) = 4032`。`Iterator Prefix` 提前关闭 100 个生成器，
检查每个生成器的前两项和关闭次数，期望值为 `100 × (40 + 2 + 1) = 4300`。
`Generic Identity` 和 `Generic Conditional` 使用相同的 1,000 次调用和输入，
仅返回类型不同，均须得到 499,500。

`Recursive Records` 遍历三层链表 128 次，每次都检查类型，期望值为
`128 × (10 + 12 + 20) = 5376`。`Promise Resolve`、`Promise Construction`
和 `Deferred Promise` 都等待 0 到 63 的整数并求和，期望值为 2,016。
三项分别通过静态方法、执行器内的回调和执行器返回后保存的回调完成。
最后一项不含定时器或调度延迟。

`Promise Chain` 和 `Typed Promise Chain` 分别用普通函数和泛型函数处理 64 次成功回调，
均返回 2,016。`Explicit Array Results` 筛出 0 到 999 的偶数，各加一后进行带初始值的
归约，期望值为 `500 × 500 = 250000`。`Declared Host Vector` 对相同输入直接使用
`declare const data: number[]`，执行相同的操作并核对同一结果。
`Loop Binding Pair` 的两项从 0 和 9,999
开始同步递增和递减，期望值为 `10000 × 9999 = 99990000`。

`Typed Session Reuse` 在每个入口各复用一个上下文。生成器产出 19 和 21，闭包为每项
加 1，累加后通过延迟完成的构造器和泛型回调返回 42。正式基准预热 16 次后执行
10,000 次。每 100 次在计时区间外检查一次结果、活动任务和任务字节，并要求
`context_bytes` 等于预热后的数值。这个检查无法覆盖未计入上下文的进程内存。

要延长同一上下文的测量时间，可对已构建的 `bench_script_ast` 指定 `--iterations`。
例如在 Windows LLVM-MinGW 下，以下命令对四个入口各计时 250,000 次。每个入口分成
100 批，每批 2,500 次。`--iterations` 使用正十进制整数，不能和 `--quick` 同时使用。
预热次数和冷编译次数不随它改变。每批次数相同，建议选择 100 的倍数以取得 100 个样本。

```powershell
slate build --preset benchmarks --target bench_script_ast
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
out/benchmarks/windows-x64/llvm-mingw-x64/bin/bench_script_ast.exe --filter "Typed Session Reuse" --iterations 250000
```

`test_script_ast` 还对同一份包含多变量循环闭包、泛型回调链和数组归约的 AST
预热 16 次并运行 512 次，检查结果、活动任务数、任务字节及前后上下文字节。
`test_script_task` 覆盖提交后释放编译计划、嵌套构造和超出配额时执行器及源句柄的状态。
`test_script_ast_oop` 还预热 16 次，再复用编译计划 1,024 次，检查逃逸闭包、
实例类型和错误写入。上下文计数只反映运行时统计范围内的保留空间。

## 内存泄漏检测

### 使用 Valgrind（Linux）

```sh
slate build --preset debug-tests --target test_script_ast_core --build-dir build/ast-debug
valgrind --leak-check=full --show-leak-kinds=all build/ast-debug/bin/test_script_ast_core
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
slate build --preset benchmarks --target bench_script_ast --build-dir build/ast-benchmarks
perf record -g build/ast-benchmarks/bin/bench_script_ast
perf report
```

### 使用 Instruments（macOS）

```sh
slate build --preset benchmarks --target bench_script_ast --build-dir build/ast-benchmarks
instruments -t "Time Profiler" build/ast-benchmarks/bin/bench_script_ast
```

### 使用 Visual Studio Profiler（Windows）

先运行 `slate build --preset benchmarks-msvc --target bench_script_ast --build-dir build/ast-benchmarks`。
在 Visual Studio 性能分析器中选择 `build/ast-benchmarks/bin/bench_script_ast.exe`
并启用 CPU 使用率采样。

---

## 持续集成

原生平台在 SDK 发布流程中运行完整的 `tests` preset。平台矩阵和依赖恢复命令见
[发布工作流](../../.github/workflows/native-sdk-release.yml)。

---

## 故障排查

### 测试失败

用 `slate test --preset tests --filter test_script_ast_core` 查看基础 AST 执行
失败用例。若基准波动较大，保持工具链和输入规模一致，分别重复采样首次准备和
热执行。排查泄漏时，用 AddressSanitizer 或 Valgrind 检查受影响的入口及其释放路径。

---

## 添加新测试

### 添加 AST 测试

1. 按范围编辑 `test_script_ast.c`、`test_script_ast_core.c`、`test_script_ast_oop.c` 或 `test_script_ast_advanced.c`
2. 添加新的 `it()` 块：
   ```c
   it("should handle new feature") {
     check(toad_script_run(ctx, "x = 42;") == 0);
     check(fabs(toad_script_get_num(ctx, "x") - 42.0) <= EPS);
   }
   ```
3. 重新编译并运行

### 添加性能基准

1. 编辑 `bench_script_ast.c`
2. 添加新的 `benchmark_t` 条目：
   ```c
   {.name = "New Benchmark",
    .script = "sum = 0; for (i = 0; i < 1000; i += 1) { sum += i; }",
    .expected = 499500,
    .iterations = 100,
    .warmup = 10},
   ```
3. 重新编译并运行

---

## 参考资料

- [Toad AST 架构](../../docs/ARCHITECTURE.md)
- [Toad API 参考](../../docs/api/api-reference.md)
- [TinyTest 文档](https://github.com/codeplea/tinytest)

---

**最后更新**: 2026-12-19
**维护者**: Toad 开发团队
