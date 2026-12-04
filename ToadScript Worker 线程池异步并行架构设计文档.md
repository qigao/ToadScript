# **ToadScript Worker 线程池异步并行架构设计文档**

**版本**：v1.0（设计草案）  
**适用模块**：Worker 调度归 `script/`（宿主运行时与 MIR/JIT 调度层）。第 3.3 节的语言前端演进归 `engine/` 的 `toad_syntax`。  
**关联源码与文档**：`docs/architecture/toad-executor-runtime.md`、`docs/architecture/engine-layering.md`、`script/include/toad/script.h`、`script/src/task.c`、`script/src/closure_analysis.c`、`script/src/mir/value_runtime.c`、`engine/src/value.c`

# **1\. 背景与设计目标**

## **1.1 现有运行时约束**

ToadScript 是一门面向宿主嵌入、数值向量与量化数据处理的动态脚本语言。根据现有架构实现（`docs/architecture/toad-executor-runtime.md`），引擎层遵循严格的**单线程串行求值契约**：

* **单分片执行器**：经公开入口初始化的根 `toad_script_ctx_t` 持有一个单 shard 的 Salts 协程执行器与一把可重入的 `env_mutex`，保证同一个 `toad_env_t` 绝不被两个线程并发求值。  
* **非线程安全的核心数据结构**：`toad_env_t` 中的变量哈希表 `vars`、函数链表 `funcs`、控制流状态（`flow`/`return_value`/`error_value`）、安全计数器（`curr_recursion`/`curr_nodes`/`curr_loop_iterations`）、`env->arena` 分配器及可变容器（`map`/`list`/`vector`/类实例字段）均无细粒度并发锁。  
* **闭包快照线程归属**：`engine/src/runtime.c` 中的闭包快照通过 `closure_owner_tid` 与 `toad_env_sweep_closures()` 在特定线程延迟回收。  
* **`async`/`await` 现状**。解析器支持 `async function`，调用会向 Task executor 提交函数体并返回 AsyncHandle。`await` 等待 AsyncHandle 或 WorkerHandle。

另一方面，`script/test/test_script_host_concurrency.cpp` 已经验证：多个**彼此独立**的 `toad_script_ctx_t`（各自拥有独立的 `toad_env_t`、模块、实例和 MIR/JIT 上下文）可以在多线程中安全并行创建、编译、执行与销毁。

## **1.2 设计目标与非目标**

**核心目标**：

* 引入 **Share-Nothing（无共享状态）Worker 线程池 \+ 值拷贝通信** 架构，使 ToadScript 能够安全利用多核 CPU 并行执行计算密集型脚本任务。  
* 与主上下文的单 shard 协程执行器无缝衔接：主脚本通过 `await` 挂起等待 Worker 结果，不阻塞主 shard 的其他任务与计时器。  
* 严守 `engine/` 与 `script/` 分层边界，所有并行调度与编解码逻辑留在 `script/` 层，不向 `engine/` 引入全局锁或并发 GC。  
* 保证 MIR 解释器与 MIR JIT 行为一致，支持协作式取消、超时控制、资源预算继承与安全关闭排空。

**明确非目标**：

* 不支持多个 Worker 线程共享或并发修改同一 `toad_env_t`、外层闭包变量或类实例引用。  
* 不在 Worker 内支持嵌套创建子线程池（防止递归提交导致线程耗尽与死锁）。  
* 不替代单 shard 协程模型：轻量的状态共享型并发仍由主 shard 协程承接，阻塞 I/O 与多核脚本计算分别按职责隔离。

# **2\. 总体架构与线程模型**

## **2.1 架构分层视图**

```
主脚本上下文 (Parent toad_script_ctx_t)
  ├─ 单 shard Salts 协程执行器 + env_mutex
  ├─ 脚本接口：worker.spawn(...) / worker.map(...) / await handle
  └─ 挂起等待：释放 env_mutex，通过 coro_executor_await_t 等待完成信号
        │                                       ▲
        │ 1. 静态准入校验 + 入参打包至中转信封        │ 4. 写回结果信封 + 线程安全唤醒 await_handle
        ▼                                       │
有界任务队列与状态槽位表 (ts_worker_pool_t, Bounded MPMC)
        │
        ▼
Worker 线程池 (N 个 OS 线程，每线程完全隔离)
  ├─ 私有 toad_script_ctx_t（独立 toad_env_t、Arena、MIR 解释器/JIT 上下文）
  ├─ 私有模块 LRU 缓存（code_hash -> toad_script_module_t*）
  └─ 独立 safe_point 与 interrupt 钩子（轮询原子取消位与超时）
```

## **2.2 核心所有权与线程不变量**

| 组件 | 归属方 | 线程安全与生命周期规则 |
| :---- | :---- | :---- |
| `ts_worker_pool_t` | 父 `toad_script_ctx_t`（或宿主共享池） | 随父上下文初始化或按需懒创建；在 `toad_script_free` 阶段先关闭准入并排空后销毁 |
| Worker `toad_script_ctx_t` | 单个 Worker OS 线程私有 | 仅由该 Worker 线程创建、求值、重置与销毁，零跨线程访问 |
| 任务槽位（`ts_worker_job_t`） | 槽位表（受池互斥锁保护） | 槽位采用 `id + generation` 校验防 ABA；终态结果保留至 `join`/`await` 消费或显式释放 |
| 中转值信封（`ts_worker_payload_t`） | 独立 `mem_pool_t` | 提交时由主线程写入并移交所有权给任务槽位；执行完后释放入参池，结果池交回主 shard 消费后释放 |
| `await_handle` | 主 shard 协程执行器 | 借用式句柄，由 Worker 完成回调通过线程安全接口触发唤醒，绝不跨完成边界持有 |

# **3\. 脚本侧 API 与 `async`/`await` 语义设计**

为避免开发者混淆"共享状态的单线程协程"与"隔离内存的多核并行任务"，在语法与 API 上显式区分两者，但**统一通过 `await` 消费**：

## **3.1 脚本接口规范**

* **`worker.spawn(target, args?, options?) -> WorkerHandle`**  
  * `target` 支持两种形态：  
    * 纯脚本函数表达式/命名函数（如 `function(xs) { ... }` 或 `x => x * 2`）。
    * 模块导出目标（如 `{module: "quant/mc.toad", entry: "simulate"}`），适合复杂多函数策略复用。  
  * `args`：可选的参数列表（`list` 或 `vector`），经白名单深拷贝传入 Worker。  
  * `options`：可选配置对象，如 `{timeout_ms: 5000, mode: "jit" | "interp"}`。  
* **`worker.map(items, fn, options?) -> WorkerHandle`**  
  * 面向向量与列表批量计算的并行语法糖：按线程池可用核数与可配置分块大小（`chunk_size`）自动切分，降低高频小任务调度开销。  
* **`await handle` / `worker.join(handle)` / `worker.join_all(handles)`**  
  * 在 `script/src/mir/value_runtime.c` 中扩展 `ts_mir_await_value` 与 `ts_mir_await_assign`：识别 `WorkerHandle`，若任务未达终态，则在主 shard 上释放 `env_mutex` 并挂起在 `coro_executor_await_t` 上；Worker 完成后唤醒协程，重新获取 `env_mutex` 并解包返回值（或在主 `env` 抛出 Worker 内产生的异常）。  
* **`worker.cancel(handle) -> bool`**  
  * 向目标槽位发出协作式取消请求；仅对非终态任务生效，返回是否成功置位取消状态。

## **3.2 静态闭包准入检查**

当 `worker.spawn` 接收脚本函数节点时，在提交前调用现有的 `script/src/closure_analysis.c`（`ts_analyze_closure`）：

* **允许**：仅访问自身形参、局部变量、内建/已导入模块函数以及顶层常量的纯函数。  
* **拒绝（Fail Fast）**：一旦检测到自由变量读取、外层变量修改或嵌套闭包捕获，立即在提交点抛出明确错误（如 `"worker.spawn requires a pure function without captured outer variables: 'count'"`），引导调用方通过 `args` 显式传值。

## **3.3 语言前端**

`toad_syntax` 已切换为手写递归下降和 Pratt 表达式解析。声明、语句和已有类型标注由递归下降处理。Worker 阶段二可以沿用现有 `await expr` 语法接入 `WorkerHandle`，协程帧、挂起和恢复由运行时负责。重启语言级 `yield`、扩展 `async` / `await` 语义和新增泛型仍是独立的语言工作。 [前端实现](engine/src/grammar/recursive_parser.c)

* **上下文关键字**。Parser 在 `map{...}`、`async function` 等语法位置赋予 `map` 和 `async` 关键字含义，这两个名称也可用于变量、形参和成员。表达式中的 `<` / `>` 按比较运算符解析。[语言参考](docs/grammar.md)
* **模板插值**。Lexer 分开扫描文本和插值边界，Pratt 解析器为插值生成带原始源码位置的子树。Engine 与 MIR/JIT 使用 AST 中的插值节点。 [词法规则](engine/parser/lexer.re) · [Engine 求值](engine/src/eval.c) · [MIR 求值](script/src/mir/value_runtime.c)
* **语法诊断**。声明、类型或表达式缺失时，解析器经现有接口报告原文件的行列和所需的语法成分。 [公开解析接口](engine/include/toad/engine.h#L20)

迁移与回滚遵循 Engine 的分层文档。语法、AST 复制和错误位置由 `test_engine_syntax` 验证，嵌套模板由 `test_script_mir_core` 验证。 [分层契约](docs/architecture/engine-layering.md#生成与验证)

# **4\. 跨线程值拷贝与所有权协议（Transferable Value Contract）**

跨线程传输严禁裸指针共享。所有入参与返回值必须经过 `worker_codec` 编解码层，写入独立的中转信封 `ts_worker_payload_t`（包含独立的 `mem_pool_t` 与字节统计器）。

## **4.1 值类型传输白名单**

| toad\_value\_type\_t 类型分类 | 传输策略 | 实现细节与边界约束 |
| :---- | :---- | :---- |
| 标量类型：`INTEGER`、`NUMBER`、`BOOL`、`NULL`、`UUID`、`DATETIME`、`DATE`、`TIME`、`DURATION`、`DECIMAL`、`MONEY`、`OFFSET_DATETIME` | 按值直接拷贝 | 固定字节布局，零堆分配 |
| 文本与容器：`STRING`、`BIGINT`、`ENUM`、`FLAGS`、`MAP`、`OBJECT`、`LIST`、`SET` | 递归深拷贝至中转 `mem_pool_t` | 复用 `engine/src/value.c` 的 `toad_value_copy_to_pool()`；强制校验最大嵌套深度（如 64 层）与累计字节上限（对齐 `max_external_value_bytes`） |
| 密集数值与二进制：`VECTOR`、`TYPED_ARRAY`、`BYTES` | 深拷贝；支持大缓冲区的**不可变零拷贝移交（Move / CoW）** | 利用 `toad_value_t` 既有的 `mem_buffer_t *storage` 与 `TOAD_VALUE_OWNED` 标记；当数据量超过阈值（如 64 KB）且支持原子引用计数时，免除量化大数组高频 `memcpy` |
| 运行时绑定类型：`FUNCTION`、`CLASS`、`INSTANCE`、`BOUND_METHOD`、`COROUTINE` | **显式拒绝并报错** | 携带源 `toad_env_t` / `toad_class_t` 指针，跨线程解引用不安全；业务对象需先经 `mapper` 序列化为 plain `map`/`object` 再传输 |

## **4.2 三段式内存生命周期流转**

1. **入参打包（主 shard 持锁期）**：主线程将 `args` 拷贝入 `job->input_payload` 的独立 `mem_pool_t`，检查字节预算与类型合法性；拷贝完成后立即与主 `env` 内存解耦。  
2. **Worker 执行与结果打包（Worker 线程内）**：Worker 取出 `input_payload`，通过 `toad_value_copy_to_env()` 或 `toad_script_value_view_t` 注入私有 `toad_script_instance_t`；执行结束后立即销毁 `input_payload` 池，并将返回值（或结构化错误 `error_code` \+ `error_msg` \+ `line`/`column`）写入 `job->output_payload`。  
3. **主线程解包与回收（主 shard 唤醒期）**：主协程恢复后，将 `output_payload` 搬入主 `env`（若为失败态则设置 `env->flow = toad_FLOW_THROW` 并填充错误信息），随后统一销毁 `output_payload` 池并归还槽位。

# **5\. 代码传递与 Per-Worker MIR/JIT 缓存策略**

为避免每个并行任务重复经历 `toad_parse -> toad_validate -> MIR_gen` 导致短任务性能倒退，采用**内容寻址 \+ Per-Worker 模块缓存**策略：

## **5.1 只读代码描述符（`ts_worker_code_ref_t`）**

* 对于函数目标：提取源码切片（或将其 AST 深拷贝为不可变只读副本，外加包装导出壳 `export("__worker_entry")`），计算 64 位内容哈希 `code_hash`。  
* 对于模块目标：记录规范化路径、文件内容哈希与导出符号名。

## **5.2 Per-Worker 模块 LRU 缓存**

* 每个 Worker 线程在其私有 `toad_script_ctx_t` 上维护固定容量（如 64 项）的 `code_hash -> cached_module` LRU 表。  
* 首次命中缺失时，在 Worker 内调用 `toad_script_module_compile()` 与 `toad_script_instance_create()` 完成 MIR/JIT 编译并缓存；后续同哈希任务直接调用 `toad_script_instance_call()`，实现微秒级任务启动。

## **5.3 防内存膨胀与上下文自愈**

* 每次任务结束后清空 Worker 临时执行帧并重置安全计数器（`curr_nodes`、`curr_loop_iterations`、`curr_recursion`）。  
* 当单个 Worker 累计执行任务数超过阈值或私有 `env->arena` / 托管内存超过水位线（如 64 MB）时，在任务间隙自动重建该 Worker 的 `toad_script_ctx_t` 与模块缓存。

# **6\. 调度状态机、取消、沙箱与关闭协议**

## **6.1 任务状态机与背压控制**

沿用 `script/src/task.c` 经过验证的槽位状态机：  
`EMPTY -> RESERVED -> SCHEDULED -> RUNNING -> {COMPLETED, FAILED, CANCELLED}`

* **有界容量与快速失败**：槽位表与任务队列默认有界（如最大并发槽位 4096、默认工作线程数 `min(CPU核数, 8)`，均可通过宿主选项配置）。队列饱和或池已进入关闭态时，立即返回容量不足错误，不做隐式阻塞，避免在主 shard 持锁期间引发死锁。

## **6.2 协作式取消与超时传播**

* 每个 `ts_worker_job_t` 持有 `atomic_int cancel_requested` 与单调时钟截止时间 `deadline_ns`。  
* Worker 在开始执行前，向私有 `ctx->env.safe_point`（覆盖 `TOAD_SAFE_POINT_LOOP`、`TOAD_SAFE_POINT_STEP`、`TOAD_SAFE_POINT_FUNCTION_ENTER`）以及 `toad_script_interrupt_fn` 注入检查回调。  
* 当 `worker.cancel(h)` 被调用、超时到期或父上下文销毁时，置位 `cancel_requested`；Worker 在下一个安全点立即中止求值并转入 `CANCELLED` / `FAILED(TIMEOUT)` 终态。

## **6.3 沙箱隔离与防线程爆炸**

* **预算继承**：Worker 上下文创建时自动继承父上下文的 `toad_script_limits`（最大递归深度、最大循环次数、最大节点预算、最大外部值字节数）以及插件授权回调（`toad_script_plugin_authorizer_fn`）。  
* **禁止嵌套建池**：Worker 上下文标记 `ctx->is_worker_isolate = 1`，在其内部禁用 `worker.spawn` / `worker.map` 注册（或调用时直接抛错），从架构上消除递归派发导致的线程池死锁。

## **6.4 安全关闭与排空（与 `toad_script_free` 对齐）**

父上下文调用 `toad_script_free()` 时执行确定性排空协议：

1. 置位线程池 `closing = 1`，拒绝新任务准入。  
2. 遍历所有非终态槽位，原子置位 `cancel_requested` 并唤醒等待队列中的 Worker 线程。  
3. 释放 `env_mutex`（若持有）并 `join` 所有 Worker 线程，等待在途任务安全退出。  
4. 统一销毁所有残留的 `input_payload` / `output_payload` 中转池与槽位表。  
5. 继续执行父上下文原有的任务/计时器注册表清理与单 shard 执行器销毁。

# **7\. 代码库模块落点与实施路线**

## **7.1 模块文件规划（遵循 `engine-layering.md`）**

| 文件路径 | 职责说明 |
| :---- | :---- |
| `script/src/worker_pool.h` / `worker_pool.c` | `ts_worker_pool_t` 线程池、有界队列、槽位状态机、Per-Worker `toad_script_ctx_t` 管理与模块 LRU 缓存 |
| `script/src/worker_codec.h` / `worker_codec.c` | `ts_worker_payload_t` 中转信封、基于 `toad_value_copy_to_pool()` 的白名单深拷贝、大缓冲区 Move/CoW 封装与字节预算校验 |
| `script/src/worker_mod.c` | 向脚本暴露 `worker.spawn` / `worker.map` / `worker.join` / `worker.join_all` / `worker.cancel` 内建模块函数，并集成 `ts_analyze_closure()` 静态准入检查 |
| `script/src/mir/value_runtime.c` & `script/src/task.c` | 扩展 `ts_mir_await_value` / `ts_mir_await_assign`，支持 `WorkerHandle` 挂起于主 shard `coro_executor_await_t` 并由完成回调唤醒 |
| `script/src/script.c` & `script/src/host/limits.c` | 在 `toad_script_ctx_t` 生命周期中集成线程池配置项、预算继承与 `toad_script_free` 排空流程 |
| `script/test/test_script_worker_pool.cpp` | 多核并行正确性、值拷贝隔离性、闭包/类实例拒绝、取消与超时、队列背压、MIR 解释器/JIT 一致性及退出排空压力测试 |

## **7.2 分阶段实施计划**

* **阶段一（核心编解码与池化执行）**：实现 `worker_codec` 值白名单中转信封与 `worker_pool` 线程池，打通 C 层提交与同步 `join` 验证。  
* **阶段二（脚本 API 与 `await` 融合）**：注册 `worker.*` 模块、接入 `closure_analysis` 纯函数准入检查，并改造 `ts_mir_await_value`/`assign` 实现主 shard 协程无阻塞挂起与唤醒。  
* **阶段三（缓存优化与批处理原语）**：落地 Per-Worker `code_hash` 模块 LRU 缓存、大向量 `mem_buffer_t` 零拷贝移交优化，以及 `worker.map` 分片并行原语。  
* **阶段四（安全加固与回归验证）**：扩展取消覆盖范围，完善 Worker Arena 水位处理、嵌套建池拦截，以及多轮并发压测与 ASan/TSan 验证。

## **7.3 阶段一内部契约**

阶段一通过 Script 内部 C 接口提交源码、导出名、执行模式和 Host 值树。采用现有
`toad_script_module_compile` 和实例调用接口限制模块可执行的调用集合。每个工作线程
持有一个私有上下文。该上下文通过同步模块接口运行任务，每个任务重新创建模块和实例。
Host 值树支持空值、布尔、整数、浮点、字符串、数组和记录。保留引擎类型身份的跨线程传输
将在脚本接口阶段接入。

线程池互斥锁保护槽位、代号和 FIFO。提交先预留槽位，再在锁外校验并复制值树，
最后在锁内提交。提交成功时，工作线程取得入参信封的所有权。调用方释放或修改
源数据的时点是提交返回。每个槽位的桥接字节、节点数和深度均有界。失败时释放
预留槽位，队列满立即报告容量不足。终态槽位保留到一次同步 `join` 消费或销毁池，
结果信封移交后可以独立于线程池释放。

`close` 停止准入并允许已提交任务执行完毕。销毁由池拥有者在提交者和等待者退出后执行，
先等待工作线程退出，再回收未消费结果和槽位。阶段一的任务执行受既有 Host 实例和
调用配额约束。主 shard 的异步唤醒、主动取消和超时在后续阶段接入。

正式回归由 `test_script_worker_pool` 覆盖。用 `slate test --preset tests --filter test_script_worker_pool`
运行 LLVM-MinGW 用例，MSVC 使用对应的 `tests-msvc` preset。

## **7.4 阶段二脚本入口**

`worker.spawn` 支持命名函数、匿名函数、箭头和模块导出目标。函数经过有界 AST
检查和闭包分析后，在提交时复制到独立 arena。模块与函数都使用 Host 显式调用策略。
传输沿用阶段一的 Host 值树，数组恢复为脚本列表。

`WorkerHandle` 绑定到同一上下文中的单次消费任务。`await`、`worker.join`
和 `worker.join_all` 共享结果消费规则。宿主调用同步等待。Task 先向 Worker 槽位登记
Executor await，再释放环境锁挂起。完成与取消都通过线程安全的 Executor 接口唤醒，
恢复后解除登记并读取结果。Task 被取消时放弃等待，Worker 句柄可由其他代码继续消费。
计时器回调可提交 Worker 并将等待交给 Task。

`worker.cancel` 与 `timeout_ms` 使用 Host 调用的协作式中断。关闭上下文先关闭
准入并排空 Task，随后回收 Worker 和 await 引用。编译和模块初始化受 Host 配额约束。
[脚本用法](docs/advanced/workers.md)

## **7.5 阶段三缓存与分片契约**

缓存条目随 Worker 线程生存。每个 Worker 保留至多 8 份编译模块，缓存键总计最多
1 MiB。源模块使用原始字节，函数快照使用包含语法结构与位置的编码。哈希命中后
比较完整键。实例仍在每个任务或分片开始时创建，回收缓存模块时也由 Worker 所在线程执行。

`worker.map` 对列表或向量逐项调用单参数脚本函数，返回单一 `WorkerHandle`。
派发前原子预留所有分片的容量，任一入参复制失败时释放本次预留。分片并行运行，
结果按原始输入索引合并。向量输入复制一次到独立缓冲，各分片读取同一份快照。
结果数组引用各分片的独立输出信封，收集完成后一次性交给 join 方。

源向量依旧由提交方拥有。入参快照使用信封内的 `mem_buffer_t`，所有分片
结束后释放快照。分片各自用有界 arena 构建结果，整个结果在公布前再次校验
字节、节点和深度。每个分片占用一个容量槽位，整批 join 后释放这些槽位。
任一分片失败时，按输入索引返回最早的失败项。取消和截止时间作用于整批。

## **7.6 阶段四取消与资源回收**

上下文关闭时，Worker 池同时关闭准入并标记未完成的任务。每个分片仍由取走它的
线程完成所有权清理。最后一个分片负责回收输入并公布唯一终态。已经完成的结果
保留原终态。Task 等待方退出后，关闭线程等待 Worker 退出并销毁线程池。内部 C 层
`ts_worker_pool_close` 仍提供允许已准入任务正常完成的排空接口。

取消与截止时间使用同一个检查，覆盖任务派发、解析与验证和 MIR 编译的阶段边界、
模块初始化和导出调用。Worker 专用 MIR 在原生循环处计入 Host 循环配额，脚本间
调用走 Host 受限值桥接，最多嵌套 32 个调用帧。初始化前注册顶层函数以保留前向调用。
单个编译阶段和同步原生调用需返回到下一检查点。Worker 线程
在池创建入口拒绝嵌套建池，脚本模块由显式调用策略拒绝访问 `worker.*`。

每次脚本提交捕获当前上下文的外部值字节上限和任务内存配额。已提交请求继续使用
原配额。Worker 在线程上销毁该次实例，转移结果后检查 64 MiB 空闲水位。超限的
临时或结果 arena 执行 reset/trim，缓存 AST arena 和缓存键达到水位时释放缓存。
保留空闲线程和基础上下文，以维持线程亲和并避免重新启动失败。水位统计覆盖
arena 和缓存键，MIR 工件随模块一并释放并受缓存条目上限约束。

