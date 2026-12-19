# Toad 原生 AST 执行速查

| 场景 | 入口 | 生命周期 |
|---|---|---|
| 直接执行源码 | `toad_script_run` | 上下文管理预备程序 |
| 同一脚本反复处理不同输入 | `toad_script_compile` 和 `toad_script_exec` | 宿主持有计划，执行时读取当前绑定 |
| 使用缓存入口 | `toad_script_run_jit` | 保留的 API 名称，实际使用有界 AST 缓存 |
| 浏览器数值函数 | `toad --emit-c --file ...` | 单独的数值子集，再由工具链生成 WASM |

## 复用计划

以下函数借用上下文，调用结束前释放编译计划。源字符串只在编译期间借用。
错误通过返回值和 `toad_script_get_error` 传播。不要在执行期间释放计划。
同一计划可在不同上下文中依次运行。

```c
#include <toad/script.h>

int run_amount(toad_script_ctx_t *ctx) {
    toad_script_compiled_t *plan = toad_script_compile(ctx, "amount = price * 2;");
    if (!plan) return -1;
    toad_script_bind_num(ctx, "price", 21.0);
    int status = toad_script_get_error_code(ctx) != TOAD_SCRIPT_ERROR_NONE ? -1 : toad_script_exec(ctx, plan);
    toad_script_compiled_free(plan);
    return status;
}
```

## 计时与资源

`slate test --preset benchmarks --label benchmark --target bench_script_ast`
比较重复源码、缓存、预备程序和独立编译计划，并单独测量新上下文的首次准备时间。
分位数按批次的单次平均延迟计算。先核对结果，再看相同工作负载下的耗时与内存。

- [测试入口和测量口径](../script/test/README.md#性能基准测试)
- [程序归属和执行模型](ARCHITECTURE.md#choosing-a-program-lifetime)
- [保留内存与资源限制](advanced/memory-policy.md)
- [旧 MIR 后端历史记录](jit-guide.md)
