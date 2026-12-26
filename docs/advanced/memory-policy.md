# 运行时内存策略

上下文、宿主和回调各自负责自己的存储。`toad_script_get_memory_stats`
给出采样时的引擎统计值。进程工作集、外部插件分配和两次检查之间的瞬时峰值另行测量。

## 所有权协议

| 存储类别 | 所有者与释放时机 |
| --- | --- |
| 预备程序、缓存和正在执行的语法树 | 上下文按引用保留。最后一个引用释放源码和 AST arena。嵌套调用期间，外层程序仍有引用。 |
| `toad_script_compile` 返回的计划 | 宿主持有，执行期间借给上下文。最后一次调用结束后用 `toad_script_compiled_free` 释放。可以在不同上下文中依次运行。 |
| 函数、类和显式类型 | 存活的定义拥有独立语法副本。调用期间借用参数声明，逃逸的绑定保存独立类型副本。 |
| 闭包和生成器 | 闭包共享被捕获变量的槽。生成器在挂起期间保留调用帧、迭代器、已求值的操作数、待写入路径和清理状态。运行边界回收不可达的循环引用。 |
| 字符串、字节、向量等数据 | 拥有者通过 `mem_buffer_t` 保留相应存储，最后一个引用负责归还。 |
| map 与 list | 容器持有键和值。跨所有者复制，借用的容器在首次写入前分离。 |
| 任务 | 任务槽持有回调和结果。Promise 的结果类型与回调类型在准入时复制到任务内存池，消费、释放或关闭后按[任务协议](tasks.md#回调类型与所有权)清理。 |
| 内建函数与上下文临时空间 | 函数临时空间只在调用期间有效。上下文临时空间可在运行边界重置并按阈值收缩。 |
| 外部输入 | 网络或宿主持有接收缓冲区，借用期限由回调约定。 |

`toad_env_get`、`toad_map_get`、`toad_list_get` 及迭代器返回借用值。
替换、删除、容器扩容或销毁所有者均可能使借用失效。执行脚本回调前应保留值或
复制必要数据。变量表扩容会移动槽位，修改容器时须在参数求值后重新查找并核对绑定版本。

`toad_value_retain` 会保留生成器、函数捕获环境和受管理的有效载荷，
包括有存储所有者的类与实例。普通 map 和 list 若需独立持有，应复制。
`toad_value_destroy` 释放 owned 临时值。跨环境传递时必须按目标 API 的
借用、复制或转移约定处理，避免对转移后的同一份存储再次释放。

网络缓冲区只在 `ws.consume` callback 期间 borrow。callback 参数绑定会复制到
callback local env；只有 callback 明确返回的值才会复制到 task 环境并逃逸。

`vstr` 只表达 borrowed view，不能成为所有权事实源；`tstr` 用于局部字符串
构建；`mem_pool_t` 用于有明确 reset/destroy 边界的存储；跨 owner 共享的 payload
使用 Salts `mem_buffer_t`。`mem_slice_t` 只适合受控的零拷贝子视图，slice 不得
长于其 buffer owner。vector 与 typed-array 也由 `mem_buffer_t` 支撑，变量替换会把
旧 buffer 归还 owner pool，而不是让环境 arena 单调增长。

Native function ABI v3 的签名是
`(argc, args, toad_env_t *env, user_data)`。`env` 是实际调用环境，也是返回值
分配的 owner domain；旧三参数 callback 不会被 wrapper 或 function-pointer cast
适配。静态 `toad_builtin_fn` 使用 `(argc, args, env, scratch)`；scratch 只在本次
调用期间有效。`toad_call_builtin()` 在销毁 scratch 前把返回值提升到 env owner，
因此 builtin 不得缓存 scratch 指针，也不得绕过该调度入口直接制造逃逸值。

## Profiles 与配额

`toad_script_memory_policy_init()` 提供 batch、interactive、service、streaming 和
sandbox 五组有界默认值。`toad_script_init()` 使用 service profile。宿主可复制
profile 后收紧阈值，再通过 `toad_script_set_memory_policy()` 应用。

四个限制都是 fail-fast 的边界配额：

- `max_context_bytes` 约束上下文、任务和临时空间的总预算。根环境的统计还包括
  活动程序、预备和缓存程序、导入模块的名称与导出值。分离的编译计划只在执行时计入该上下文。
  `peak_context_bytes` 取三类统计合计的历史采样峰值。
- `max_task_bytes`：task callback 完成时检查单个 task 环境与终态结果预算。
- `max_external_value_bytes`：单个网络/宿主输入值预算。
- `scratch_trim_threshold_bytes`：run 结束时触发 scratch reset + trim 的阈值。

外部值在复制前检查，因此不会为超额 frame 分配 script storage。task/context 配额
在所有权稳定的完成边界检查；一次尚未返回的 native/字符串操作可能产生瞬态峰值，
宿主仍需用进程级内存限制处理 allocator/OS OOM。无效配置、活动 task/timer 期间的
策略切换、超额外部帧与完成时超额 task 都立即失败。
context 超过总预算后进入 exhausted 状态，后续执行被拒绝；宿主必须读取错误、销毁
context 并按业务恢复，运行时不会静默降级。算法实现中不逃逸的局部工作数组仍可使用
栈、Salts pool 或与第三方 API 对称的 allocator；它们不属于脚本值 owner graph，
也不计作 managed payload 的兼容旁路。

```c
toad_script_memory_policy_t policy;
toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);

if (!ctx) return -1;
if (toad_script_memory_policy_init(TOAD_SCRIPT_MEMORY_STREAMING, &policy) != 0) {
  toad_script_free(ctx);
  return -1;
}
policy.max_external_value_bytes = 512U * 1024U;
if (toad_script_set_memory_policy(ctx, &policy) != 0) {
  toad_script_free(ctx);
  return -1;
}
```

## Streaming API

`ws.consume(timeout_ms, callback)` 是唯一的 WebSocket 接收入口。transport frame 在
callback 返回后立即释放；旧 `ws.recv()` 已删除，并且不会注册 alias 或复制适配器。

```ts
var ok = ws.consume(5000, (message) => {
    process_message(message);
    return 1;
});
if (ok == 0) throw "receive failed";
```

callback 返回字符串、bytes、map 或 list 时，该返回值会逃逸并计入 task 配额；纯
流处理 callback 应返回数字、布尔或 null。背压是同步的：下一帧只在 callback
完成后接收。

## 方案选择与影响

WebSocket 数据路径的候选方案：

1. context arena 持有每一帧：实现简单，但长连接占用单调增长，排除。
2. 为旧 `ws.recv` 增加隐式 ring/自动失效：会让已保存字符串悬空或偷偷复制，排除。
3. 所有 value（包括容器和对象图）统一引用计数：循环图回收和对象身份成本过高，
   排除；仅对连续 payload 使用 `mem_buffer_t` 引用计数。
4. external borrow + callback-local copy + escape copy：边界明确、每帧可回收，并与
   当前 evaluator 的环境所有权一致，采用。

公开行为变化是 `ws.recv` 被 `ws.consume` 取代；脚本需要把帧处理移入 callback。
HTTP、timer 与 task 的同步脚本语义不变。迁移成本集中在 WebSocket 消费者；构建时
对旧名称的查找失败，运行时调用旧名称也会明确报错。

精简后的 `toad_value_t`（64 位下由 88 字节收缩至 48 字节，移除 `storage_aux`、
紧缩 `toad_datetime_t`/`toad_enum_value_t`/`list`/`function` 布局）升级了 Native ABI
（`TOAD_SCRIPT_NATIVE_ABI_VERSION = 4`）。所有宿主 callback 和二进制插件必须使用
同一轮 ABI 编译，不提供旧布局 adapter。

回滚只能整体回退本次 API/脚本迁移，不提供运行时 fallback。验证范围包括函数
注册、并行 task 连接隔离、等待取消、帧配额、profile 校验、内存统计和 Polymarket
长运行示例。
