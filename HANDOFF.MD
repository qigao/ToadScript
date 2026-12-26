# 上游拆分 SDK 迁移记录

## 2026-12-26 彻底去有栈化：无栈 VM 协程 + 轻量事件循环（S1–S3，零 ABI 变更）

- **架构与设计文档**：新增 [docs/architecture/stackless-vm-runtime.md](docs/architecture/stackless-vm-runtime.md)，
  同步更新 [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md)、[docs/advanced/tasks.md](docs/advanced/tasks.md)、
  [docs/advanced/timers.md](docs/advanced/timers.md)、[docs/architecture/toad-executor-runtime.md](docs/architecture/toad-executor-runtime.md)
  及 [docs/grammar.md](docs/grammar.md)。
- **S1（VM 栈帧瘦身 + 引擎无栈异步协程状态机，提交 `9d7ca14`）**：
  - `engine/src/vm/vm_exec.c` + `engine/src/runtime.c`：将 `vm_run_engine_inner` ~20 KiB 局部栈缓冲移至
    根环境堆复用 `vm_exec_scratch_t`（带 `in_use` 重入回退）；`llvm-objdump` 实测栈帧由 `0x4db8`（19,896 B + `___chkstk_ms`）
    降至 **`0x368`（872 B，0 次 `___chkstk_ms`）**。
  - `engine/src/generator.c` + `engine/include/toad/detail/evaluation.h` + `engine/src/iterator.c`：新增
    `toad_async_coro_create`、`toad_generator_set_stackless_await`、`toad_coro_step`（返回
    `TOAD_STEP_ERROR`/`DONE`/`YIELDED`/`AWAITING`），支持 `async function` 与 `async function*`
    在表达式内 `await`、`for await`、`yield`/`yield*` 与 `return <AsyncHandle>` 处无栈挂起。
- **S2（轻量懒启动事件循环 + 彻底移除 `coro_executor` / `minicoro`，提交 `287f277`）**：
  - 新增 `script/src/event_loop.{h,c}`（按需懒启动单线程事件循环、侵入式 FIFO 就绪队列 + $O(\log N)$
    二进制最小堆定时器）；纯同步脚本上下文零后台线程。
  - 重写 `script/src/task.c`、`script/src/timer.c`、`script/src/worker_pool.{h,c}`、`script/src/worker_mod.{h,c}`、
    `script/src/script.c`、`script/src/internal.h`、`script/module.json`：代码库 `script/`、`engine/`、`modules/`
    对 `coro_executor` / `minicoro` 引用归零；`task.sleep(ms)`、`task.yield()`、`task.join(id)` 改为返回
    `Promise`（`AsyncHandle`）并须配合 `await`（在顶层、`async` 函数和 `task.spawn` 中均可使用），
    使用独立等待槽 `[capacity .. 2*capacity-1]` 避免挤占用户任务容量配额；迁移全部测试与 4 个 `.toad` 示例。
  - 踩坑记录：
    1. `async function*` 在 `TOAD_STEP_AWAITING` 恢复时，`generator_step` 需用 `state->awaiting_resume`
       区分内部 `await` 恢复与外部 `next(arg)` 传参，避免对 `return Promise.resolve('done')` 误用 `TNext` 类型检查；
    2. `try_suspend_on_awaitable` 与 `on_job_ready` 必须在入 `TS_TASK_WAITING` 前（及获取 `env_mutex` 后）
       复检 `j->cancelled` 并及时取消/自动释放内部等待原语，防止取消竞态导致定时器残留或槽位滞留。
- **S3（Micro-VM 无栈协程 `toad_vm_coro_state_t` + `VM_OP_YIELD`）**：
  - `engine/src/vm/{vm_internal.h,vm_compile.c,vm_exec.c}` + `engine/src/generator.c` + `engine/src/internal.h`：
    为标量 `function*` / `async function*`（`TOAD_NODE_GENERATOR_FUNCTION` / `TOAD_NODE_FUNCTION_EXPRESSION`）
    编译 `VM_OP_YIELD` 字节码块（`chunk->is_generator = 1, chunk->is_func = 0`），运行时以紧凑
    `toad_vm_coro_state_t`（16B 头 + `num_regs * 16B`，典型 80–256 B，零 AST 帧分配、零 `vm_scratch`）
    直接分派，不支持特性透明回退 AST 并保留 `TOAD_VM_ENABLED` / `toad_vm_set_enabled(0)` 开关等价性。
  - 踩坑记录：生成器函数 AST 节点类型为 `TOAD_NODE_GENERATOR_FUNCTION`（非 `TOAD_NODE_FUNCTION_DEFINITION`），
    且必须保持 `chunk->is_func = 0` 避免 `toad_vm_exec_func` 误将生成器调用当作普通函数直接求值。
- **验证证据（Windows x64 LLVM-MinGW Clang 23.1.4）**：
  - `slate test --preset tests`：**63/63 通过**；`slate build --preset release`：通过（0 告警）；
  - `slate test --preset asan-tests`（12 个核心/OOP/AST/task/timer/worker/host 目标）：**12/12 通过，0 ASan 错误**；
  - `bench_script_ast`（S2 -> S3 对比，`exec_ast` / `exec (compiled)`）：
    - `Generator Iteration (1k yields)`：`227.7 -> 101.6 us` p50（**2.24×**，均值 `0.267 -> 0.104 ms` **2.58×**）
    - `Generator Expressions (1k resumes)`：`958.4 -> 460.2 us` p50（**2.08×**，均值 `1.048 -> 0.461 ms` **2.27×**，较 M4 提速 **5.33×**）
    - `Async Generator (64 yields)`：均值 `0.825 -> 0.513 ms`（S3）→ **`93.0 us` p50 / `0.108 ms` 均值（S4 宿主微任务直排 + 槽位环境复用，较 S3 再提速 5.89× / 较 S2 提速 7.64×，纯 `async`/`async*` 零后台线程启动）**
    - `Batched Async Generator (8 x 8 yields)`：`340.5 -> 208.4 us` p50（均值 `587.4 -> 230.6 us`，**2.55×**）
    - `Typed Promise Chain (64 callbacks)`：`203.7 -> 190.3 us` p50；`Promise Chain (64)`：`145.4 -> 137.2 us` p50；`Promise Resolve (64)`：`49.8 -> 48.5 us` p50
    - `Typed Session Reuse`：`221.9 -> 197.1 ms`（10k 次，`20.07 -> 19.42 us` p50，**1.13×**）
  - **S4（宿主微任务直排 + 任务槽环境原地复用 + `{value, done}` 直构，提交 `bcef070`）**：
    - `script/src/task.c`：`TS_PROMISE_GENERATOR`、`async function`（负 ID 异步协程）及宿主侧 `awaiter` 唤醒接入宿主 FIFO `ready_head` 微任务直排，无需唤醒后台事件循环线程即可同步推进纯计算异步步进，遇真正异步等待（`task.sleep`/`yield`/worker）再无缝交由事件循环；
    - `engine/src/runtime.c` + `script/src/task.c`：新增 `toad_env_try_reset_child`（保留清洁的 `toad_var_table_t` 与 `<= 16 KiB` arena slab 并调用 `mem_reset`，超限或销毁/扩容时释放），消除高频 Promise 槽位 `calloc`/`free` 与 4 KiB slab 抖动；
    - `engine/src/map.c` + `generator.c` + `task.c`：新增 `toad_val_iter_result` 一次构造 2 槽内联 `{value, done}` 小对象。
  - **S5a（Micro-VM 异步函数 `VM_OP_AWAIT_CALL` + 协程 `try/catch/finally` PC 表与上值支持）**：
    - `engine/src/vm/{vm_internal.h, vm_compile.c, vm_exec.c}` + `engine/src/{eval.c, generator.c, internal.h}`：
      - 新增 4 条协程字节码指令：`VM_OP_AWAIT_CALL`（支持标量参数直传 `eval_vm_await_target` 复用 `eval_member_call_body` 零重复分派，涵盖 `Promise.resolve(...)`、`task.yield()`、`task.sleep(...)`、异步函数调用与外层 handle 变量，语句级 `await` 恒安全、表达式级 `await` 依赖类型检查器持久化契约或纯标量表达式保证 soundness）、`VM_OP_THROW`、`VM_OP_UNWIND_JMP`（跨 `try/finally` 的 `break`/`continue`）与 `VM_OP_END_FINALLY`；
      - 新增紧凑 PC 异常处理表 `toad_vm_try_handler_t` 与懒分配挂起完成栈 `toad_vm_pending_comp_t`（正常路径零额外分配，支持 `finally` 内 `yield`/`await`、`it.return()`/`it.throw()`、运行时可捕获异常、嵌套 `try/catch/finally` 及中断销毁清理）；
      - 为 Micro-VM 协程开放标量上值 `GETUPVAL`/`SETUPVAL`（每步入口及同步 `await` 后重绑定槽位以免疫外层 `hash_map` rehash，覆写非标量旧值前销毁防泄漏）；
      - `toad_async_coro_create` 按需编译标量 `async function` 体（`toad_vm_compile_async_body`）并直接进入 Micro-VM 协程；
    - 验证证据（Windows x64 LLVM-MinGW Clang 23.1.4）：
      - `slate test --preset tests && slate build --preset release`：**63/63 通过**（含新增 `test_engine` 4 个 `try/finally`/上值生成器与 `async` 协程字节码编译断言及 VM 开关等价测试、`test_script_ast` 端到端 `async function`/`async function*` 回归），release 构建 0 告警；
      - `slate test --preset asan-tests`（12 个核心/OOP/AST/task/timer/worker/host 目标）：**12/12 通过，0 ASan 错误**；
      - `bench_script_ast`（`exec (compiled)` p50）：`Async Function Loop (64 awaits)` **`53.2 us`**（~0.83 us/await，接近顶层 `Promise Resolve (64 awaits)` `49.4 us`），`Iterator Prefix (100 closes)` **`111.3 us`**，`Async Generator (64 yields)` **`93.6 us`**。
  - **S5b（Micro-VM `for...of` 直连 VM 生成器/向量 + 自有对象零拷贝移动赋值）**：
    - `engine/include/toad/types.h` + `engine/src/grammar/parser.c` + `engine/src/vm/{vm_internal.h, vm_compile.c, vm_exec.c}` + `engine/src/{eval.c, generator.c, internal.h}`：
      - 为 `TOAD_NODE_FOR_IN` 增加 `bytecode` 槽（`toad_node_copy` 清空）并新增 `VM_OP_FOR_OF_NEXT` 指令，将标量 `for (let/const x of ...)` 编译为 Micro-VM 循环，运行期直连同步 Micro-VM 生成器（经 `vm_coro_step_core` 零装箱 `toad_reg_t` 输出 + 共享 `loops_rem`/`nodes_rem` 预算，退出/早退复用 `eval_iterator_close` 完整保留 `finally` 与异常优先级）与 `TOAD_VAL_VECTOR`；同时修正循环块外层变量 `slot_depth` 扣除 VM 消除的词法层数 `c->scope_depth`，避免内层同名遮蔽误命中外层槽位；
    - `engine/src/runtime.c` + `engine/src/eval.c`：新增 `toad_env_move_object`，在 `eval_store_assignment` 对无注解/无契约的自有 `TOAD_VAL_OBJECT`/`TOAD_VAL_MAP` 覆写直接移动所有权（免去每轮 `item = it.next(...)` 的第二次深拷贝与释放）；
    - 验证证据（Windows x64 LLVM-MinGW Clang 23.1.4）：
      - `slate test --preset tests && slate build --preset release`：**63/63 通过**（含新增 `test_engine` 4 个 `for...of` 字节码编译断言与 break/continue/return/finally/遮蔽/已耗尽生成器 VM 开关等价回归）；
      - `slate test --preset asan-tests`（12 个核心/OOP/AST/task/timer/worker/host 目标）：**12/12 通过，0 ASan 错误**；
      - `bench_script_ast`（`exec (compiled)` p50）：
        - `Generator Iteration (1k yields)`：`115.7 -> 25.0 us`（**4.63× vs S5a / 9.11× vs S2**，`exec_ast` `24.1 us`，~25 ns/yield）
        - `Generator Expressions (1k resumes)`：`509.0 -> 401.4 us`（**1.27× vs S5a / 6.11× vs M4**，`exec_ast` `394.9 us`）
  - **S5c（`new Promise` 非逃逸内联 executor 零拷贝快速路径）**：
    - `engine/src/oop.c`：`construct_promise` 对单参数 `TOAD_NODE_FUNCTION_EXPRESSION` 直接构造借用 `TOAD_VAL_FUNCTION`（`closure_env = NULL`，同步以调用方 `env` 为父作用域运行，并保留 `eval_node_tick` 与位置跟踪），跳过每轮 `toad_capture_function`、4 KiB 捕获池、`toad_cell_t` 堆提升、全局闭包链自旋锁与 `toad_node_copy`；同时合并 `eval_class_instantiation` 对 `Promise` 的两次查找为单次 `toad_env_lookup`。
    - `script/test/test_script_task.c`：新增非逃逸 executor 回归（覆盖循环内逃逸嵌套闭包每轮独立 `let i` 捕获、延迟结算、`async` executor、同步 `throw`、实例方法 `this` 捕获及 `function*` 拒绝）。
    - 验证证据（Windows x64 LLVM-MinGW Clang 23.1.4）：
      - `slate test --preset tests && slate build --preset release`：**63/63 通过**，release 构建 0 警告；
      - `slate test --preset asan-tests`（12 个核心/OOP/AST/task/timer/worker/host 目标）：**12/12 通过，0 ASan 错误**；
      - `bench_script_ast`（`exec (compiled)` p50）：
        - `Promise Construction (64 awaits)`：`447.8 -> 103.5 us`（**4.33×**，`exec_ast` `450.9 -> 100.0 us` **4.51×**）
        - `Deferred Promise (64 settlements)`：`377.5 -> 187.4 us`（**2.01×**，`exec_ast` `382.0 -> 184.0 us` **2.08×**）
  - **S5d（容器零拷贝移动、非逃逸序列回调借用与调用/查找/类型检查热路径优化）**：
    - `engine/src/{value.c, sequence.c, runtime.c, eval.c, internal.h, var_inline.h}`：
      - 新增 `toad_value_is_movable_container`、`toad_list_reserve`、`toad_list_push_owned` 与 `TOAD_BIND_MOVE` / `toad_env_bind_local_move`，并跳过纯内联标量/可移动容器列表的懒 `value_pool` 堆分配；在 `Array.from`（`toad_collect_iterable`）、`sequence_sorted`（排序完成后直接移出自有 `state.source` 列表）、`eval_sequence_method`（`.map`）、`eval_store_assignment`（`let`/`const`/`var` 及覆写赋值）与 `eval_call_frame` 空 arena 返回中直接转移堆自有容器所有权；同时在 `mc_ctx_t` 传递 `receiver_owned` 标志，链式临时序列（如 `rows.filter(present).map(amount)`）免除二次快照深拷贝；
      - 新增 `eval_call_args_borrow`，对内建同步序列方法（`map`/`filter`/`forEach`/`reduce`/`reduceRight`/`every`/`some`/`find`/`findIndex`/`flatMap`/`findLast`/`findLastIndex`/`sort`/`toSorted`）与未遮蔽的 `Array.from` 内联非逃逸箭头回调（排除 `generator`/`async`/`bind_receiver` 与泛型外层作用域）直接构造借用 `TOAD_VAL_FUNCTION`（`closure_env = NULL`），保留 `eval_node_tick` 与位置跟踪；
    - `engine/src/{registry.c, eval.c, var_inline.h, oop.c, runtime.c, typecheck/tc_runtime.c}`：
      - `toad_call_cache_slot_t` 记录 `var_absent`（与根 `map_epoch`/`structure_epoch` 联动），`eval_application_node` 经 `toad_call_cache_lookup_func` 跳过无重绑定参数脚本函数调用前的失败 `hash_map_get` 探测；`toad_fast_find_entry` 支持单层词法块（如 `for (let i = 0; ...)`）穿透至根 `map_cache`；
      - `eval_call_frame` 对纯只读体（`ro_mode == 1`）免除 `definition` 自旋锁 `retain`/`release`，为参数投影类型使用栈上 `param_views[TOAD_FRAME_SLOTS]`，并放开类型谓词（`toad_is_predicate`）与非基础契约标量的栈槽/借用快路径；`eval_class_value_instantiation` 改用栈上 `buffer[TOAD_INLINE_ARGS]` 替代每次 `new` 的 `eval_expand_args` 堆分配；`tc_value_matches`/`toad_check_value` 提前内联 `tc_fast_primitive_match` 并直解 `TOAD_TYPE_PARAMETER`。
    - `engine/test/test_engine.c`：新增 3 组回归测试（借用序列回调的逃逸内层闭包/类 `this`/常规 `function` `bind_receiver`/自定义 `.map` 存回调、容器移动的值语义独立性/字符串池所有权/`int64[]` 物化/`const` 重声明清理、`call_cache` 跨运行遮蔽失效/撒谎泛型谓词抛错/`>2` 参数泛型构造）。
    - 验证证据（Windows x64 LLVM-MinGW Clang 23.1.4）：
      - `slate test --preset tests && slate build --preset release`：**63/63 通过**，release 构建 0 警告；
      - `slate test --preset asan-tests`（12 个核心/OOP/AST/task/timer/worker/host 目标）：**12/12 通过，0 ASan 错误**；
      - `bench_script_ast`（全量 49 项零回退，`exec (compiled)` p50 S5c -> S5d）：
        - `Stable Callback Sort (64 records)`：`193.0 -> 150.1 us`（**1.29×**）
        - `Typed Record Pipeline`：`28.20 -> 22.17 us`（**1.27×**）
        - `Typed Array Callbacks (1k inputs)`：`31.50 -> 25.00 us`（**1.26×**）；`Declared Host Vector (1k inputs)`：`31.80 -> 25.30 us`（**1.26×**）
        - `Generic Callback Pipeline (128 inputs)`：`319.3 -> 257.0 us`（**1.24×**）
        - `Typed Session Reuse (10k)`：`19.32 -> 15.70 us`（**1.23×**）
        - `Explicit Array Results (1k inputs)`：`32.30 -> 27.10 us`（**1.19×**）
        - `Generic Key Projection (1k reads)`：`670.0 -> 573.1 us`（**1.17×**）
        - `Generic Factory (100 instances)`：`357.2 -> 308.4 us`（**1.16×**）
        - `Recursive Records (128 walks)`：`454.7 -> 408.4 us`（**1.11×**）
  - **S5e（Micro-VM 只读借用 `TOAD_REG_MAP`/`TOAD_REG_STR` 寄存器、`VM_PRIM_CONTRACT` 结构契约快检与列表序列/排序 VM 化）**：
    - `engine/src/vm/{vm_internal.h, vm_compile.c, vm_exec.c}` + `engine/src/{map.c, runtime.c, sequence.c, internal.h, typecheck/tc_runtime.c}`：
      - 保持 `sizeof(toad_reg_t) == 16` 不变，新增只读借用寄存器标签 `TOAD_REG_MAP = 4`（`flags: 1=OBJECT, 0=MAP`）与 `TOAD_REG_STR = 5`（`aux = len`，`flags` 标记 NUL 终止与无内嵌 NUL），以及 `VM_OP_MAP_GET_K`（常量键成员读取与字符串 `.length`）、`VM_OP_MAP_INDEX`（动态字符串键索引读取）、`VM_PRIM_STRING`、`VM_PRIM_CONTRACT`；严禁在生成器/协程与可写外层变量加载中引入借用寄存器，顶层返回或外层写回时自动 `toad_value_clone_to_env`，对不支持的算术/比较/非 `null`/非 `string==string` 的宽松 `==`/`!=`（如 `map == map`）经 `fail_nonscalar_bail` 透明回退 AST 抛出与解释器完全一致的类型错误；
      - `engine/src/map.c` 新增 `toad_map_storage_get_ptr` / `toad_map_storage_count`；`vm_reg_truthy` 按 `toad_map_storage_count > 0` 保持 Toad 空对象 `{}` 为假语义；`vm_check_map_record` / `vm_check_reg_contract` 支持无分配快速校验记录与递归接口契约（深于 16 层或引用超 256 次无缝委托 `toad_type_accepts`）；`vm_bind_resolved_contracts` 支持非泛型 `VM_PRIM_CONTRACT` 与多参数泛型借用实参（如 `read<T, K>`），`runtime.c` `eval_call_frame` 透传 `site->type_args` 至 `toad_vm_exec_func`；
      - 扩展 `toad_vm_exec_vector_seq` 支持 `TOAD_VAL_LIST` 与复用已编译（含泛型）函数块（如 `rows.filter(present).map(amount)`），并新增 `toad_vm_exec_sort_indices` 在 `sequence_sorted` 中以纯 VM 比较器直接驱动稳定归并排序（保留 `cmp <= 0` 稳定性、非有限数抛错与无损回退）；
      - 踩坑记录：
        1. `tc_shape` 会对递归 `TOAD_TYPE_RECORD` 生成浅拷贝，导致 `type_needs_object_materialize_inner` 单锚点指针比较失效并在 `depth > 8` 误判返回 `1`；改为复用 `toad_type_path_t` / `toad_type_parent` 路径环检测后 `Recursive Records` 顺利进入 Micro-VM；
        2. Toad 解释器 `eval_binary_values` 对 `map == map` / `map == 0` / `string == number` 等宽松 `==`/`!=` 会抛出类型错误（仅 `===`/`!==` 对任意类型安全），VM 必须经 `vm_reg_eq_supported` 检查并在不支持对上回退 AST；
        3. Windows 下 ASan 线程栈仅 1 MiB，测试跨 128 层调用栈的 `vm_slow_call_fallback` 时不可同时运行 140 层深递归 AST 对比或构造 140 层深嵌套 map（会触发 ASan 栈溢出）。
    - `engine/test/test_engine.c`：新增 S5e 回归套件（`Generic Key Projection`、`Recursive Records` 字节码编译与 `toad_vm_exec_loop == 1` 断言、>128 层 `TOAD_REG_MAP` `vm_slow_call_fallback`、>16 层 `Link` 委托、深层恶意节点/错误键/重赋 `VM_PRIM_CONTRACT` 参数报错、空对象真值与 `===`/`==` 奇偶性、返回值深拷贝独立性、列表泛型 `map`、未打包 `int64` 列表 `map` 与稳定 VM `toSorted` 及非法比较器报错）。
    - 验证证据（Windows x64 LLVM-MinGW Clang 23.1.4）：
      - `slate test --preset tests && slate build --preset release`：**63/63 通过**，release 构建 0 警告；
      - `slate test --preset asan-tests`（12 个核心/OOP/AST/task/timer/worker/host 目标）：**12/12 通过，0 ASan 错误**；
      - `bench_script_ast`（同机未降频时段实测，`exec (compiled)` p50 S5d -> S5e）：
        - `Generic Key Projection (1k reads)`：`573.1 -> 44.5–52.9 us`（**10.8×–12.9×**，`compile_ast` `22.1 us`）
        - `Recursive Records (128 walks)`：`408.4 -> 66.0 us`（**6.19×**，较 M4 `1,008.7 us` **15.28×**，`compile_ast` `27.7 us`）
        - `Generic Callback Pipeline (128 inputs)`：`257.0 -> 174.9 us`（**1.47×**，较 M4 `717.7 us` **4.10×**，`compile_ast` `33.6 us`）
      - 未验证范围：`Stable Callback Sort` 在最终修复后因宿主机进入降频状态（`compile_ast` 由 `~17 us` 升至 `~206 us`），绝对耗时未做同频横向对比；MSVC、Linux/macOS/Android 与 `wasm-tests` 需在对应平台/CI 验证。
  - 未验证范围：MSVC、Linux/macOS/Android 与 `wasm-tests` 需在对应平台/CI 验证。

## 2026-12-26 轻量标量寄存器 Micro-VM 与小对象/生成器/序列快路径

- **轻量 16B 标量寄存器 Micro-VM（M1–M4，零 ABI 变更）**：
  - 新增 `engine/src/vm/{vm_internal.h, vm_compile.c, vm_exec.c}` 并注册于 `engine/module.json`；
    编译产物为不可变 32 位三地址指令块，归属 `ast->arena`（`toad_node_copy` 清空 `bytecode` 保证
    `test_script_worker_pool` 并发安全）；提供 `TOAD_VM_ENABLED` / `toad_vm_set_enabled()` 开关。
  - **M1（标量循环 + 向量 + 数学）**：16B 拆箱 `toad_reg_t`、融合 `FORPREP_I`/`FORLOOP_I`、
    `VEC_GET_F`/`VEC_SET_F`/`VEC_ADD_F`（COW 校验）与 `MATH1`/`MATH_MIN`/`MATH_MAX`。
  - **M2（扁平调用栈）**：512 寄存器栈（8 KB）+ 128 层 `CallInfo` 栈、`CALL_VM`、顶层直入
    `toad_vm_exec_func`、超深递归回退 `eval_call_frame` 并同步配额与安全点。
  - **M3（OOP 内联缓存）**：`GETFIELD_IC`/`SETFIELD_IC`（含 `cmeta_bool` 同步、只读与类型契约校验）、
    实例方法 `CALL_METHOD` 与 `super.method` `CALL_SUPER`。
  - **M4（序列/闭包/访问器/标量泛型）**：`toad_vm_exec_vector_seq` + 栈上瞬态块批量执行向量回调；
    `GETUPVAL`/`SETUPVAL`/`CALL_FREE` 闭包上值读写与变量闭包调用（`closure_pool` 懒堆分配避免栈帧
    `_chkstk` 开销）；编译 OOP `get`/`set` 属性访问器与 `++`/`--`（新增 `VM_PRIM_VOID`）；调用点单态化
    标量泛型函数与方法（`is_generic`、`vm_bind_resolved_contracts`）。
  - **Micro-VM 分派融合与代码生成优化（零 ABI 变更）**：
    - `engine/src/vm/{vm_internal.h, vm_compile.c, vm_exec.c}`：新增 7 条融合指令
      `JGE_K`/`JGT_K`/`JLE_K`/`JLT_K`（常量右操作数比较并跳转）、`MODK_JNZ`/`MODK_JZ`
      （`(x % K) == 0 / != 0` 融合，保留 `%` 节点为除零报错位置）与 `LOOP_JMP`（对 `while`
      及一般 `for` 循环做循环倒置，消除每轮无条件 `JMP`）；`DIV`/`DIVK`/`MOD`/`MODK` 新增
      2 的幂位运算/精确 IEEE-754 倒数 `(1023 - sh) << 52` 与 32 位无符号快路径（`INT64_MIN`
      经无符号取负避免 UB）。
    - `engine/src/internal.h` + `engine/src/class.c`：移除未使用的 `toad_vm_field_binding_t::declared_type`，
      将字段绑定表步长由 40B 压至 32B（2 的幂）。
    - `engine/src/vm/vm_exec.c` 汇编级调优与踩坑记录：
      1. Windows x64 ABI 下 16B `toad_reg_t` 值返回/值传参会触发栈槽中转与 store-to-load forwarding
         停顿（`vm_fast_i64_div` 改为 `void` 输出指针后恢复 ~320 us；`vm_reg_truthy`/`vm_reg_to_double`/
         `vm_reg_*`/`vm_write_scalar_value` 改为 `const toad_reg_t *`、`GETFIELD_IC`/`GETUPVAL` 改用
         `vm_reg_from_value_ptr` 消除 48B `toad_value_t` 拷贝）；
      2. 向 `VM_NOINLINE` 慢路径直接传 `&loops_rem`/`&nodes_rem` 会迫使 LLVM 将预算计数器溢出到栈，
         改在 `VM_UNLIKELY` 块内使用局部临时变量回写；
      3. 缩小热路径 handler 后，LLVM `BranchFolding` 会把 62/98 个 computed-goto `VM_NEXT()` 尾部合并为
         共享间接跳转，导致 BTB 预测失效；在 `VM_NEXT()` 加入零字节 `__asm__ volatile("" : "+r"(vm_tgt_) : "i"(__LINE__))`
         后恢复 158 个独立间接跳转，`Loop Binding Pair (10k)` 由 `201.8 -> 104.7 us`、`OOP Direct Field R/W (10k)`
         由 `259.6 -> 130.5 us`（**1.99×**）、`Typed Array Callbacks (1k)` `43.1 -> 31.1 us`（**1.39×**）、
         `Closure Updates (1k)` `36.0 -> 26.8 us`（**1.34×**）、`Declared Host Vector (1k)` `43.5 -> 32.4 us`（**1.34×**）、
         `Break/Continue (100k)` `681.5 -> 507.8 us`（**1.34×**）、`OOP Method Field R/W (10k)` `340.1 -> 256.7 us`（**1.32×**）、
         `OOP Method Calls (10k)` `255.1 -> 209.2 us`（**1.22×**）。
    - `engine/test/test_engine.c`：新增 `matches interpreter for VM fast div/mod and fused constant-compare branches`
      回归，比对 VM 开关一致性并验证 `MODK_JNZ` 模零 fail-fast。
  - 踩坑记录：
    - `body->data.block.is_readonly_body` 为只读纯函数标记（非禁止编译），`bind_receiver` 对所有普通
      `function` 均为 1，均不得误拦截；
    - `toad_bind_contract` 对裸 `TOAD_TYPE_PARAMETER` 不触发投影，需在绑定后显式 `vm_resolve_type_param`；
    - 带泛型形参的方法以 `"name:U"` 形式注册，需用 `toad_class_lookup_method` + `arg_count` 匹配（排除跨继承重载）。
- **非标量运行期快路径（小对象/序列/生成器）**：
  - `engine/src/map.c`：`toad_map_storage_t` 内联 4 槽短键（`< 24` 字节）与懒初始化 `mem_pool_t`/`hash_map_t`，
    第 5 键原子升级至 CSTL 哈希表；纯标量键值零 pool 分配；`engine/test/test_engine.c` 补充小对象增删/长键/
    迭代/升级回归，`script/test/test_script_basics.c` OOM 压测循环上限由 200 调至 400 以匹配减半后的小对象内存占用。
  - `engine/src/sequence.c` + `engine/src/runtime.c` + `engine/src/var_inline.h`：`sequence_sorted` 与 `Array.from`
    接入 `toad_seq_fast_begin/call/end`，支持只读函数借用对象/字符串实参，并在空 arena 时零拷贝移动返回自有对象。
  - `engine/src/generator.c`：每生成器 16 槽直映 `contains_yield` 缓存（消除递归复制 128B `toad_node_t`）、
    帧/表达式复用池去除整块 `memset`（~450–650B/次）与标量值直返快路径。
  - `engine/src/class.c` + `oop.c` + `runtime.c` + `gc.c` + `vm_exec.c`：移除每实例 CSTL `hash_map_t`
    （`field_table_t`），所有实例字段（含动态字段）统一以 `field_slots[]` 为唯一事实源，并在 arena 分配的
    `instance_meta_t` 内联 4 槽（含 `slot_revisions` 与 CMeta 投影，超 4 字段时自动升级为堆数组）；
    实例捕获作用域改用 `toad_var_table_t::owner_class` 直接持有类引用，彻底免去 `"@class"` 触发的每实例
    `hash_map_t` 分配；`VM_OP_SETFIELD_IC` 省去双写 `entry_val`。（`Generic Factory (100 instances)`
    `625.7 -> 322.2 us` 提速 **1.94×**，单实例峰值内存降 ~3.9 KB）。
- **验证证据（Windows x64 LLVM-MinGW Clang 23.1.4）**：
  - `slate test --preset tests`：**63/63 通过**；`slate build --preset release`：通过（0 告警）；
  - `slate test --preset asan-tests`（12 个核心/OOP/AST/limits/task/worker 目标，`ASAN_OPTIONS=detect_leaks=0:halt_on_error=1`）：
    **12/12 通过，0 ASan 错误**；`codegraph sync .` 已同步。
  - `bench_script_ast`（48 项完整套跑总时长 `1m44s (Base) -> 52s (Ph7) -> 11s`，`exec (compiled)` p50）：
    - `Pure Loop (100k)`：`26,395.9 -> 9,298.2 (Ph7) -> 326.1 us`（**28.5× vs Ph7 / 80.9× vs Base**）
    - `Math sqrt (10k)`：`5,113.2 -> 1,911.9 -> 55.2 us`（**34.6× / 92.6×**）
    - `Vector Access (10k)`：`3,352.7 -> 1,780.9 -> 67.9 us`（**26.2× / 49.4×**）
    - `Function Calls (10k)`：`5,597.2 -> 2,768.0 -> 171.1 us`（**16.2× / 32.7×**）
    - `OOP Method Calls (10k)`：`7,810.4 -> 3,782.6 -> 264.8 us`（**14.3× / 29.5×**）
    - `OOP Inherited Method Calls (100k)`：`101,014.4 -> 47,873.8 -> 2,840.2 us`（**16.9× / 35.6×**）
    - `Generic Identity / Conditional / Method (1k)`：`403–458 (Ph7) -> 25.0 / 25.5 / 31.2 us`（**14.7–16.8×**）
    - `Getter and Setter Updates (1k)`：`1,210.8 -> 617.5 -> 43.9 us`（**14.1× / 27.6×**）
    - `Closure Updates (1k)`：`593.3 -> 229.4 -> 37.4 us`（**6.1× / 15.9×**）
    - `Typed Array Callbacks (1k)`：`731.9 -> 220.5 -> 44.8 us`（**4.9× / 16.3×**）
    - `Stable Callback Sort (64 records)`：`1,359.4 -> 829.7 (M4) -> 183.8 us`（**4.5× vs M4 / 7.4× vs Base**，内存 `239 KB -> 86 KB`）
    - `Generator Expressions (1k resumes)`：`2,453.5 (M4) -> 888.6 us`（**2.76×**）
    - `Recursive Records (128 walks)`：`1,008.7 (M4) -> 422.3 us`（**2.39×**）
    - `Generic Callback Pipeline (128 inputs)`：`717.7 (M4) -> 312.3 us`（**2.30×**）
    - `Batched Async Generator (8 x 8)`：`957.5 (M4) -> 434.1 us`（**2.21×**）
  - 未验证范围：本机无 `cl.exe` 与 `emcc`，MSVC（`switch` 分派路径）、Linux/macOS/Android 与 `wasm-tests` 待 CI 覆盖。

## 2026-12-25 Native ABI v4 与 AST 运行时重构

- **瘦身 `toad_value_t`（ABI v4）**：64 位下 `sizeof(toad_value_t)` 由 88 字节压缩至
  48 字节（`_Static_assert(sizeof(toad_value_t) == 48)`，`TOAD_SCRIPT_NATIVE_ABI_VERSION = 4`）。
  移除 `storage_aux`（`TOAD_VAL_ENUM`/`TOAD_VAL_FLAGS` 将 `type_name\0symbol\0` 打包进单一
  `mem_buffer_t *storage`），紧缩 `toad_datetime_t`（16B）、`toad_enum_value_t`（32B）、
  `toad_typed_array_t`（24B）、`list`（24B，31 位容量带溢出 fail-fast），函数元数据
  （`arg_count`/`access_level`/`is_static`）移入 16B 头部 `aux16`/`flags`。
- **消除 `map.c` 删除线性扫描**：`engine/src/map.c` 的 CSTL 哈希表值改为 `toad_map_entry_t`
  （`{key, value}`），移除 `toad_map_find_key_slot`，$O(\text{capacity})$ 删除改为均摊 $O(1)$。
- **求值与作用域热路径优化**：
  - 非生成器函数调用与词法块复用按根环境隔离的 `toad_call_frame_t` 空闲链（上限 16），
    消除热路径每帧 `malloc`/`free`；`toad_var_table_t` 改为 8 个内联槽 + 延迟初始化 `hash_map_t`
    + 根/模块表 16 槽 epoch 校验直映缓存；跳过普通子帧 `error_msg[256]` 全量清零和全局闭包链自旋锁。
  - `toad_eval` 在进入 `try_fast_expr` 前做语法 + 原子标记门控，避免非流赋值/方法调用误触发 CFlow 探查；
    新增内联标量释放、标量二元运算和原始类型契约标量赋值快路径。
- **模块化 `typecheck/` 与运行期原始契约快路径**：6,798 行 `engine/src/typecheck.c` 拆分为
  `engine/src/typecheck/` 下 `tc_internal.h`、`tc_algebra.c`、`tc_generics.c`、`tc_check.c`、
  `tc_runtime.c`，在 `toad_type_accepts`、`toad_check_value`、`toad_bind_contract` 增加 $O(1)$
  原始标量快路径。
- **MIR/JIT 死代码清理与 WebSocket task 隔离**：从 `<toad/engine.h>` 与 `engine/src/runtime.c`
  移除 21 个已无调用方的 MIR-JIT OOP lowering 导出（净减 717 行）；新增
  `toad_script_current_task_token()` 并在 `modules/net/src/mod_http.c` 接入 `net_ws_owner()`，
  同步修正 `docs/advanced/tasks.md` 中关于同步 `CHttp` 与 `transport` 的文档矛盾。
- **Phase 2 深度热路径与 `runtime.c` 结构拆分**：
  - `engine/src/eval.c` + `engine/src/runtime.c`：新增单次查找标量原地更新
    `toad_env_update_scalar`（覆 `i++`/`j--`/`sum += i`/`x *= y` 且完整保留
    `max_nodes` 计数、溢出 fail-fast 与原始契约校验）；在 `eval_condition` 增加直连标量比较快路径；
    将 `TOAD_NODE_BINARY_OP` 拆出 `eval_application_node` 缩小算术栈帧；消除
    `TOAD_NODE_MEMBER_CALL` 和 `eval_member_set` 对变量 receiver 的二次查找。
  - `engine/src/class.c`：修复热路径 `toad_class_get_instance_field_access`/`type` 每次读写都重复
    遍历原型链的 `class_sync_prototype_instance_fields`（引入全局原子 `toad_class_field_epoch` +
    每类 `field_sync_epoch`，降至 $O(1)$）；新增全局 `toad_class_method_epoch` 校验的 4 槽直映方法缓存
    `method_table_t.cache`（支持自有与继承方法）及单次查找 `toad_instance_get_field_with_access`。
  - `engine/src/runtime.c`：`TOAD_FRAME_SLOTS` 调优至 6，在 `eval_call_frame` 为非生成器 `"this"`
    与原始标量形参直写内联槽位（跳过 `bind_entry`/`annotate_binding`），空 arena 跳过 `mem_destroy`。
  - 拆分 5,761 行 `engine/src/runtime.c` 为 `runtime.c`（4,203 行，核心环境/帧池/闭包/GC/解构）、
    `oop.c`（822 行，访问控制/类定义与实例化/访问器/Promise 构造与调用封装）与 `methods.c`（770 行，
    内建类型成员与方法分派），由 `engine/module.json` 注册。
- **Phase 3 调用帧零分配销毁、实例槽缓存与 `eval.c` 拆分**：
  - `engine/src/runtime.c`：
    - `release_frame_env()` 为无溢出、无捕获、纯内联标量/借用槽且空 arena 的池化帧跳过
      `toad_env_free()`，直接归还 `free_frames`；
    - `toad_var_table_new()` 延迟初始化 `hash_map_t`（消除 `Promise.resolve`/`.then`/空任务作用域的堆表分配）；
    - `toad_value_retained_bytes()` 增加内联标量 $O(1)$ 返回；`var_local()` 对 1–2 字符短标识符免 `strcmp` 调用；
    - `eval_call_frame()` 仅在 `argc != std_args || is_variadic` 时扫描参数注解。
  - `engine/src/class.c` + `engine/src/eval_access.c`：
    - `field_table_t` 增加按类字段索引懒分配的 `slot_entries` 直达缓存（新增字段 `hash_map_put` 时整表清零，
      实例销毁时释放），热路径字段覆写消除 `hash_map_get`；
    - 新增 `toad_class_get_instance_field_meta()` 与 `toad_instance_set_field_at_checked()`，
      将 `eval_member_set` 的 3 次字段扫描合并为 1 次，且 `this.x = ...` 跳过无意义的 `toad_check_element` 查找。
  - `engine/src/eval.c` + `engine/src/eval_access.c`：
    - `toad_eval`、`eval_for`、`eval_while` 展开单语句无声明简单块，`eval_block_contents` 对无声明块跳过
      `eval_prepare_block`；
    - 将 3,419 行 `engine/src/eval.c` 拆分为 `eval.c`（2,454 行）与 `eval_access.c`（1,014 行，集合索引、
      成员访问与嵌套写入路径），注册于 `engine/module.json`。
- **Phase 4 静态词法槽位解析与内联快路径**：
  - `engine/include/toad/types.h`：利用 `toad_node_t` 头部 `type` 与 `arena` 间原有 4 字节对齐空洞新增
    `uint16_t slot_depth` 与 `uint16_t slot_index`（`sizeof(toad_node_t)` 零增长，`toad_node_copy` 自动保留，
    未校验 AST 默认 0 安全回退）。
  - `engine/src/resolve.c`（由 `validate.c` 在验证与类型检查后调用）：按运行期精确作用域边界为函数、
    方法/构造函数（`this` 占 0 号槽）、词法 `for`/`for-in` 与词法块内的变量读写、赋值、`this`/`super`
    写入 `(slot_depth, slot_index)`，并在溢出槽位、`catch` 遮蔽或函数闭包边界自动截断，防止越界误命中。
  - `engine/src/var_inline.h`（仅 `eval.c`/`runtime.c` 私有引用）：将内联槽位与根作用域 `map_cache` 查找、
    标量赋值、原地算术更新直接内联进 `eval.c`（消除 Windows x64 4 寄存器 ABI 下的跨 TU 栈参数溢出），
    并把 `TOAD_NODE_THIS` 与整数 `*`/`/`/`%`（含溢出与除零 fail-fast）合入 `eval.c` 热路径。
  - `engine/test/test_engine.c`：新增 `Static Lexical Slot Resolution` 回归（覆盖函数参数/嵌套块/词法 `for`
    槽位断言，以及 >6 变量槽位溢出遮蔽、`catch` 遮蔽与闭包捕获一致性）。
- **Phase 5 Promise 延迟组合子微任务快路径与 `runtime.c` 最终拆分**：
  - `script/src/task.c` + `script/src/task.h` + `script/src/script.c`：
    - 为非生成器 Promise 组合子（`.then`/`.catch`/`.finally`/`Promise.all`/`allSettled`/`race`/`any`）
      引入 `deferred_wait`（上游未就绪时不占协程栈，由 `task_finalize` 激活）与宿主侧 `deferred_ready`
      FIFO 队列（`ts_async_await` 内联按 FIFO 排空，避免宿主↔执行器线程切换）；`ts_env_unlock`（递归深度归零前）
      与 `ts_env_suspend_unlock` 通过 `atomic_int has_ready` 零锁快检并调用 `ts_task_flush_ready()` 将未 `await`
      的就绪组合子冲刷到 `ctx->executor`。
    - 为 `count <= 1` 的单源 Promise 内联 `ts_promise_group_t`（消除 `calloc`/`free`）；引入
      `cond_waiters` 计数避免无等待者时的 `sync_cond_broadcast`；修正 `script/src/script.c` 一处 `uint32_t` 格式告警。
    - `async function*`（`TS_PROMISE_GENERATOR`）保持运行在 `ctx->executor` 以完整支持 `task.yield()`/`task.sleep()`。
    - `script/test/test_script_task.c` 新增微任务非同步触发、FIFO 顺序、`deferred_ready`/`deferred_wait` 取消与宿主退出冲刷回归。
  - `engine/src/pattern.c`（480 行）+ `engine/src/gc.c`（657 行）：从 `engine/src/runtime.c` 拆出解构模式与循环 GC/内存统计/深层释放子系统，
    `runtime.c` 由 5,761 行累计降至 2,966 行（-48.5%），共享私有声明集中于 `engine/src/var_inline.h` 并注册于 `engine/module.json`。
- **Phase 6 命名/内建调用缓存、依赖类型快选与序列回调单帧复用**：
  - `engine/src/registry.c` + `engine/src/var_inline.h` + `engine/src/runtime.c`：
    - 为根环境表懒分配 32 槽直映 `call_cache`（按 `root->structure_epoch`、`map_epoch` 与原子 `g_registry_epoch`
      三重校验，且校验无中间局部遮蔽、仅在无同名根变量时缓存内建），消除热路径 25+ 次 `env->funcs` 线性扫描、
      全局注册表互斥锁与 `bsearch`；将 `normalize_numeric_args` 延迟至真正需要的 native/builtin 调用并跳过无整数参数的 48B 拷贝；
      `call_builtin_at` 增加内联标量直返与空 `scratch` 跳过 `mem_destroy`。
  - `engine/src/eval_access.c` + `engine/src/typecheck/{tc_internal.h, tc_generics.c, tc_runtime.c}`：
    - 长度 <64 的字符串 map 读写键改用栈缓冲（保留内嵌 NUL 的 fail-fast 校验），消除 `v[k]` 的每读 `malloc`/`free`；
    - `tc_value_matches` 在 `tc_dependent` 分支先调用 `tc_bind_dependent_view` 免空 `mem_pool_t` 分配，
      并在 `tc_selected_operand` 增加单字段 record `infer` 条件类型（`T extends { k: infer V } ? V : Fallback`）直选。
  - `engine/src/sequence.c` + `engine/src/runtime.c`：
    - 新增 `toad_seq_fast_begin/call/end`，为非生成器/非泛型/非守卫/非 `safe_point` 的 1–2 参数纯脚本回调在
      `eval_sequence_method` 循环内复用单帧（与 Phase 4 词法槽位直连），遇非标量、闭包捕获、局部变量或异常时完整清理/回退。
  - `engine/test/test_engine.c`：新增 `Call Cache and Sequence Fast Frame Invalidation` 回归（覆盖局部/根变量遮蔽内建、
    函数重定义失效、序列回调闭包捕获、异常传播与混合类型回退）。
- **Phase 7 零分配 Promise Settler 与只读函数借用实参快路径**：
  - `engine/include/toad/types.h` + `engine/src/oop.c` + `engine/src/runtime.c` + `script/src/worker_mod.c`：
    - 利用 `toad_value_t.flags` 空闲位 `TOAD_FUNC_FLAG_PROMISE_SETTLER` / `TOAD_FUNC_FLAG_PROMISE_REJECT` 与
      `data.function` 内联 `promise_ticket`（`sizeof(toad_value_t)` 保持 48B），`toad_promise_settler`
      返回静态模板 `TOAD_VAL_FUNCTION` 零堆分配值（消除每 Promise 的闭包作用域、7 个 AST 节点与全局闭包链自旋锁）；
      `eval_function_value` 直接分派至 `__toad_promise_settle`（命中 `call_cache`），`worker_mod.c` 与
      `toad_seq_fast_begin` 显式识别并隔离。
  - `engine/src/resolve.c` + `engine/src/internal.h` + `engine/src/typecheck/tc_runtime.c` + `engine/src/runtime.c`：
    - `toad_resolve_slots` 静态标记纯读函数体 `block.is_readonly_body`（1 = 无任何写/外变/外部调用/闭包且仅直接读取参数属性；
      2 = 仅含自身直接递归调用）；`eval_call_frame` 在 `toad_type_needs_object_materialize` 为假时以 `is_borrowed = 1`
      直写内联槽位，跳过 `object`/`map`/`string` 实参整表深拷贝与完整 `toad_env_free`（别名变量调用 `saved(obj)` 不走模式 2）。
  - `engine/test/test_engine.c` + `script/test/test_script_task.c`：新增只读借用别名隔离/函数重定义/独立返回副本回归，
    以及跨 `toad_script_run` 逃逸的零分配 Promise resolver 回归。
- **对抗式代码审查与安全加固（修复 3 项 HIGH + 4 项 MED）**：
  - `script/src/task.c` + `script/src/script.c` + `script/src/internal.h`：`finish_inline` 围绕 `run_promise` 保存/恢复
    `ts_task_current_job`（消除内联 `.then()` 自引用死锁与 `fail_task()` 污染根环境）并移除表达式中段的全量
    `toad_env_sweep_closures` 调用（防止同线程 UAF）；`fn_yield`/`fn_sleep`/`fn_join` 强制校验处于执行器协程线程；
    `ts_async_await` 在 `sync_cond_wait` 期间保存/清空 `ts_task_current_job`、登记 `waiting_on` 并改用
    `ts_env_suspend_unlock_no_flush` 彻底消除 `s->mutex` 锁顺序脆弱性。
  - `engine/src/eval.c`：`eval_strict_equal` 按 `TOAD_FUNC_FLAG_PROMISE_SETTLER | TOAD_FUNC_FLAG_PROMISE_REJECT` 与
    `promise_ticket` 区分不同 Promise resolver/rejecter；`eval_binary_node` 将借用保护扩展至函数/协程/OOP 左操作数。
  - `engine/src/runtime.c`：`eval_call_frame` 在存在 `TOAD_VAL_INSTANCE`/`TOAD_VAL_CLASS` 实参时关闭只读借用（防止 getter 副作用引发 UAF）；
    `toad_seq_fast_begin` 拦截 `owner_class != NULL`（静态私有方法访问控制）与非基础返回契约（`int64[]` 等物化）。
  - `engine/src/registry.c`：`mod_cache_find_entry` 沿 `env->parent` 链查找，统一根模块函数的冷/热 `call_cache` 可见性。
  - 对应回归全部加入 `engine/test/test_engine.c` 与 `script/test/test_script_task.c`，并在 Release + ASan 下全部通过，
    `slate install --preset release --prefix build/slate-stage` 验证通过。
- **验证证据（Windows x64 LLVM-MinGW Clang 23.1.4，Phase 1–7 累计）**：
  - `slate test --preset tests`：63/63 通过（含 Phase 1–7 全部新增回归）。
  - `slate build --preset release`：全部目标构建成功。
  - `slate test --preset asan-tests`（`ASAN_OPTIONS=detect_leaks=0:halt_on_error=1`）：
    `test_engine*`、`test_oop`、`test_net_ctx`、`test_script_ast*`、`test_script_task`、
    `test_script_worker_pool` 全部通过，0 ASan 告警。
  - `slate test --preset benchmarks --label benchmark --filter bench_script_ast`（48 项同机对照基线，
    `exec (compiled)` p50 口径，完整套跑总时长 `1m44s -> 50–52s`，全集中位数提速 **~+95%**）：
    - Phase 7 新增跃升：`Generic Key Projection (1k)` `2281.3 -> 592.7–863.3 us`（**2.64×–3.85×**，较 P6 **2.07×–3.01×**）、
      `Stable Callback Sort (64)` `1359.4 -> 732.3 us`（**1.86×**，较 P6 +60.5%）、
      `Promise Construction (64)` `360.0 -> 264.0 us`（**1.36×**，较 P6 +13.2%）、
      `Deferred Promise (64)` `458.9 -> 346.0 us`（**1.33×**，较 P6 +11.0%）、
      `Typed Session Reuse` `37.43 -> 18.81 us`（**1.99×**，常驻内存再降 2 KB）。
    - 全阶段累计代表项：`Promise Chain (64)` `826.9 -> 152.5 us`（**5.42×**）、
      `Nested Loop (10k)` `2.563 -> 0.578 ms`（**4.44×**）、
      `Typed Promise Chain (64)` `860.8 -> 201.7 us`（**4.27×**）、
      `Generic Key Projection (1k)` `2.281 -> 0.593 ms`（**3.85×**）、
      `Explicit Array Results (1k)` `763.8 -> 217.1–224.3 us`（**3.41×–3.52×**）、
      `Loop Binding Pair (10k)` `4.571 -> 1.532 ms`（**2.98×**）、
      `Pure Loop (100k)` `26.396 -> 9.298 ms`（**2.84×**）、
      `Math Functions (mixed, 10k)` `10.794 -> 3.723 ms`（**2.90×**）、
      `Complex Expression (10k)` `12.140 -> 4.387 ms`（**2.77×**）、
      `Math Functions (sqrt, 10k)` `5.113 -> 1.912 ms`（**2.67×**）。
  - 未验证范围：本机无 `cl.exe` 与 `emcc`，尚未在 MSVC / Linux / macOS / Android 矩阵与 `wasm-tests` 上复测。

## 原生 AST 运行时替换 MIR 后端

- 脚本执行改为引擎 AST 解释器：`script/src/ast_exec.c` 实现
  `toad_script_run_ast`、`toad_script_compile_ast(_node)`、
  `toad_script_exec_ast(_result)`；`toad_script_run_jit` 作为兼容入口指向同一
  AST 执行路径并保留 JIT 缓存统计字段。`script/src/mir.c`、`script/src/mir/`
  与 `script/src/mir_mod.c` 已删除，`vcpkg.json`、`third_party/vcpkg.json`、
  `vcpkg-configuration.json` 和模块清单不再依赖 `mir-jit`。
- Host 模块/实例（`host/module.c`、`host/instance.c`）直接在 runtime 环境
  求值模块 AST；初始化器先提升顶层函数定义以支持前向调用，并跳过顶层
  `export(...)` 元数据调用。无绑定时按 owner 注册表为独立 runtime 绑定
  host callback 适配器，导出调用直接使用绑定后的 `toad_func_t`，不依赖名称查找。
- CFlow 内核改为 AST 执行：`graph/cflow_ast_kernel.c/.h` 取代
  `cflow_mir_kernel.c/.h`；`cflow_text_kernel.c` 直接计算行长度/非空结果。
  引擎新增 `try_fast_expr` 钩子，仅对显式 `stream.` 管线在节点预算计数前
  尝试 CFlow，普通 `|>` 管线与向量字面量保持原有解释器语义；CFlow lambda
  求值不继承 legacy `max_nodes` 限制以维持显式 CFlow 屏障测试。
- 浏览器数值 AOT（`aot.c`、`aot_emit_c.c`）直接遍历已准入 AST 生成 C；保留
  IEEE/NaN、`&&`/`||` 短路、循环标签与幂/fmod 导入语义，先写入临时流，失败
  时不会留下半成品输出。`examples/browser_numeric.toad` 通过
  `python script/app/test/verify_wasm.py <toad.exe> examples/browser_numeric.toad`
  验证（含负向编译失败用例）。
- 引擎侧修复：`&&`/`||` 短路；空向量字面量返回向量；一元 `!`/`+`/`-`；
  `null` 在算术中按 0 处理且保留显式 `null == null` 语义；`for` 的
  `continue` 正确执行 post；闭包快照可解析根环境注册的 native/script 函数；
  具名函数作为值传入高阶函数可调用。脚本上下文默认不设置 legacy
  `max_nodes`/`max_loop_iterations` 上限（Host 实例与调用预算仍显式安装）。
- 验证：`slate test --preset tests` 全部 63 个目标通过；`slate build --preset release`
  成功；上述 `verify_wasm.py` 通过。测试文件 `test_script_ast*` 与
  `test_script_cflow_ast_kernel` 已按 AST 后端命名（原 MIR 内部目标与用例已移除）。

## 原生 AST 的生命周期与性能基准

函数返回容器、循环覆盖闭包和重复载入源码时曾保留不再使用的分配。
准备槽、兼容缓存和执行中的 import 现在共享程序所有权，AST arena 与源码只记账一次。
函数定义持有自己的函数体，活动调用和函数值保持定义有效，替换无引用绑定时回收旧值。
CFlow 根据当前词法环境解析管线输入，函数形参保留在该次调用的局部环境。
AddressSanitizer 放大了求值器和前缀表达式解析器的栈帧。求值按节点类型分派到独立的
辅助函数，前缀运算符改为迭代处理，并保留既有解析深度上限。

早期复测入口是 `slate test --preset benchmarks --label benchmark`。
当前四入口的结果见[完整基准和持续运行](#windows-x64-上的完整基准和持续运行)。
当时的 `bench_script_ast` 在同一个 AST 后端测量热源码、兼容 API 缓存命中和已准备 AST 的执行；
首次准备在新上下文中单独计量，计时仅包含 `toad_script_compile_ast`。
每个用例在计时前核对三种入口的结果，执行失败或结果不一致时返回非零状态。

Windows 11 x64，AMD Ryzen 9 7940HX，LLVM-MinGW Release。完整基准 4/4 通过。
每次脚本执行的平均耗时如下。

| 用例 | 热源码 `run` | AST 缓存 `run_jit` | 已准备 `exec_ast` | 首次准备 |
|---|---:|---:|---:|---:|
| 短算式，10 万次测量 | 1.373 µs | 0.746 µs | 0.636 µs | 4.350 µs |
| 10 万次数值累加，100 次测量 | 96.83 ms | 125.39 ms | 112.67 ms | 22.117 µs |
| 10 万次继承方法调用，20 次测量 | 1.801 s | 2.025 s | 1.821 s | 16.920 µs |

独立进程用 Release `toad.exe --eval 'print(42);'` 计量，从启动到退出。先预热
5 次，记录 40 次，中位数 7.307 ms，P95 8.493 ms。长循环每个用例先预热 1 次，
记录 5 次独立进程的中位数，脚本输出核对最终迭代数。峰值工作集另由 Windows
`PeakWorkingSet64` 采样，单位为 MiB。

| 循环体 | 100 万次耗时中位数 | 2.5 万次峰值 | 100 万次峰值 |
|---|---:|---:|---:|
| `n+=1;` | 0.748 s | — | — |
| `v=f();`，`f` 返回 `map {a:1}` | 3.671 s | 5.57 | 5.57 |
| `v=f();`，`f` 返回 `list(1,2,3)` | 2.682 s | 5.50 | 5.48 |
| `v=f(i);`，`f(x)` 返回 `y=>x+y` | 3.487 s | 5.59 | 5.59 |

普通测试和 Windows AddressSanitizer 测试各通过 63 个目标，Release 构建及浏览器
WASM 测试通过。Windows ASan 使用 `ASAN_OPTIONS=detect_leaks=0:halt_on_error=1`。
这组历史结果限于已测路径和机器。历史 MIR-JIT 同机对照尚未执行。
后续 MSVC 配置与验证见[双工具链验证](#windows-双工具链的-ast-验证)。

## 语法与 AST 执行回归

- 赋值和解构在右侧正常完成后提交，嵌套的抛出表达式保留先发生的异常。
  `const` 在当前作用域绑定，直接赋值、解构和 CFlow 快路径均拒绝重赋值。
- 成员调用先求值接收者，参数可能改写绑定时保持接收者有效。首轮 ASan
  回归定位到 legacy 流曾自行释放 `filter`、`map`、`count` 的接收者。
  当时将临时接收者的释放统一到分派层。
- `switch` 消费自身的 `break`。默认参数按顺序读取当前调用的形参和闭包捕获，
  失败后直接传播。普通脚本只为尚无绑定的名称提供前向定义，同名覆盖在执行到
  声明时生效。
- 三元两侧接受同样的表达式，箭头函数可使用赋值表达式作为函数体，词法与解析
  合作识别有符号整数的最小值。浮点相等、除法和取余留给执行后端处理，分别
  保持原生运行时和浏览器 AOT 的浮点规则。
- Windows LLVM-MinGW 验证通过。普通和 AddressSanitizer 套件各 63 个目标，
  Release 构建通过，`slate test --preset wasm-tests --label wasm` 通过 1 个目标。
  ASan 使用 `ASAN_OPTIONS=detect_leaks=0:halt_on_error=1`。

## 移除 Engine 旧流执行路径

- 已准入的数值和文本管线由 CFlow 执行。Engine 仍构造流值，并按
  `stream.<source_kind>.<method>` 调用显式注册的 provider。其他流方法抛出
  `Unsupported stream method`，未捕获时由脚本入口返回运行时错误。
- 依赖旧实现的捕获或副作用回调、动态 `reduce` seed、记录和异构列表管线、
  `forEach`、裸文本 `lines/split` 及通用文本变换现在报错。
  需要扩展这些用法时，在 CFlow 或对应 provider 中定义准入和执行语义。
- 表达式位置的已准入数值 `map/filter` 复用 CFlow 物化入口。回归覆盖跨语句
  流值、函数实参、provider 分发，以及失败时保留赋值目标且不运行回调。
- Windows LLVM-MinGW 验证。`slate test --preset tests` 和
  `slate test --preset asan-tests` 各通过 63 个目标，`release` 构建通过，
  `slate test --preset wasm-tests --label wasm` 通过 1 个目标。
  `slate test --preset benchmarks --label benchmark --filter bench_script_cflow`
  通过。Windows ASan 使用 `ASAN_OPTIONS=detect_leaks=0:halt_on_error=1`。

## CFlow 流工厂的调用边界

- `stream.of(xs)` 和 `xs.stream()` 原先在赋值位置会物化为 CFlow 流值，
  直接用作返回值或实参时走 Engine 构造器，后续 `count()` 无法准入。
  赋值与调用表达式现在复用同一套终结及物化入口，源仍需满足 CFlow 的数值准入条件。
- 数值 `stream.of` 和文本 `stream.text` 的匹配使用当前词法环境。存在同名
  `stream` 值时由普通成员分派调用其方法。
- 修改前两个新增 TinyTest 用例均失败，修改后 CFlow 四个目标通过。
  Windows LLVM-MinGW 的常规及 ASan 套件各通过 63 个目标，Release 构建通过，
  `wasm-tests` 和 `bench_script_cflow` 各通过 1 个目标。
  Windows ASan 使用 `ASAN_OPTIONS=detect_leaks=0:halt_on_error=1`。

## CFlow 文本输入的所有权与异常

- `split` 先求值文本，再求值分隔符。分隔符求值可以替换文本绑定，
  因此 CFlow 在求值分隔符前 retain 借用的文本，完成同步切分和结果复制后
  统一释放。回归验证替换绑定时仍按原文本产生 token。
- CFlow 识别求值器已有的 `throw` 并将它交给原异常处理路径。
  之前脚本捕获异常后返回成功，宿主的错误码却仍为 `TOAD_SCRIPT_ERROR_RUNTIME`。
  回归同时检查原异常值、失败的赋值、捕获后宿主状态和未捕获异常的返回值。
- Windows LLVM-MinGW 常规和 ASan 套件各通过 63 个目标，
  `slate build --preset release`、`slate test --preset wasm-tests --label wasm`、
  `slate test --preset benchmarks --label benchmark --filter bench_script_cflow`
  均通过。ASan 使用 `ASAN_OPTIONS=detect_leaks=0:halt_on_error=1`。

## CFlow 数值回调异常与一元运算

- 数值回调在局部环境抛出异常时，CFlow 将异常值复制到调用方后释放局部环境。
  除零异常的字符串可能借用局部错误缓冲区，因此仅传播控制流和错误消息
  会让捕获变量得到 `null`。回归同时验证原赋值保持、捕获后的管线和宿主错误码。
- AST 将一元 `!`、`+`、`-` 表示为无左操作数的节点。CMeta 准入分析
  对这些节点沿用实际操作数的效果，避免把合法数值回调判为未知效果。
- 两个回归用例修改前均失败。修改后 `slate test --preset tests` 通过
  63 个目标，`slate build --preset release`、`slate test --preset wasm-tests --label wasm`
  和 `slate test --preset benchmarks --label benchmark --filter bench_script_cflow`
  通过。`slate test --preset asan-tests --filter cflow` 通过 4 个目标。
- 完整 ASan 套件通过 62 个目标，`test_script_task` 的容器结果配额用例
  达到轮询上限后仍有 1 个活动任务。单独运行
  `slate test --preset asan-tests --filter test_script_task` 通过该目标，耗时约
  29.6 秒。Windows ASan 使用 `ASAN_OPTIONS=detect_leaks=0:halt_on_error=1`。

## AST 列表增长与任务配额回归

- 上一节的 `test_script_task` 超时发生在构造 600 个带字符串的 map 时。
  `list.push` 在每次追加时复制已有列表，复杂实参还会触发接收者复制。
  变量表也会为每次写入重建整表快照。现在 CSTL 哈希表直接持有绑定，
  闭包捕获、导入、内存记账和销毁读取同一张表。绑定复制失败时保留旧值或撤销新项。
- `push` 在参数求值后查找可写绑定，先复制新增项再扩容。前置参数、
  下标接收者及 `for-in` 输入跨越可能改写绑定的执行时保留独立值。
  `first(xs, xs.push(5))` 在原实现的四元素列表上读取首项失败，现已通过。
  下标在转换为 `size_t` 前检查范围，避免 `4294967296` 被窄化为零。
- Windows LLVM-MinGW 的 `slate test --preset tests` 和
  `slate test --preset asan-tests` 均通过 63/63。ASan 使用
  `ASAN_OPTIONS=detect_leaks=0:halt_on_error=1`。配额用例保留原负载和等待上限，
  新增超额及释放后内存归零断言，在最终 ASan 全套中耗时 173.84 ms。
  `slate build --preset release` 和 `slate test --preset wasm-tests --label wasm` 通过。
- `slate test --preset benchmarks --target bench_script --label benchmark`
  的 `list.push 600 maps (prepared AST)` 每批执行一次已准备的脚本，
  每个 map 携带 256 字节字符串。各测 5 批，修改前平均 2751.615 ms
  （1878.190–5072.177 ms），修改后平均 5.336 ms（4.706–5.942 ms）。
  `slate test --preset benchmarks --label benchmark --filter bench_script_cflow` 和
  `slate test --preset benchmarks --label benchmark --filter bench_script_ast`
  均通过。完整 AST 基准在预热后对比热源码、AST 缓存和已准备 AST 的结果。

## AST 写入、暂停和泛型签名的回归定位

- 若 `x.rows[0] += ...` 在右侧替换 `x.rows` 后仍写中了新数组，先检查写入选择和
  提交之间的版本。分配器可能把旧地址分给新数组。字段按实际声明者跟踪版本，
  列表和记录只在选中的路径上记写入。相邻字段的更新不应取消原写入。
  `test_script_ast` 同时覆盖普通执行、`yield` 暂停、提前返回和异常。
- 展开迭代器结果时，列表容量和元素归属由 `toad_list_push` 维护。直接增长
  `items` 会脱离原存储及其释放协议。暂停在解构默认值时，迭代器、当前项和
  暂存写入都属于生成器。显式退出由内向外关闭并运行 `finally`，回收废弃对象
  时只释放引用。对应的释放测试预热 16 轮后重复 1,024 轮，另保留一个实例恢复。
- `Promise.allSettled` 的两种结果有不同字段。类型检查按 `status` 区分分支，
  不能把所有结果合成一行无条件存在的 `value` 和 `reason`。普通类中只有参数注解
  的方法仍由运行时选择重载，带返回注解或泛型参数的方法还需检查调用点。
- ASan 曾在无效泛型调用上报告 `tc_specialize` 返回局部 `invocation` 后继续读取。
  失败时立即返回，避免把调用栈上的临时签名当作持久结果。比较泛型方法要区分
  类参数、方法参数、本地映射键和 `infer` 名称。绑定依声明顺序匹配，不能假定
  接口和实现用相同的名称。
- 验证类型保存时把定义和调用拆成两次 `toad_script_run`。第二次可能只有
  `inputs.filter(has)`，没有类型语法。验证器需要读取保留的数组注解和回调签名，
  并把推断出的类型实参存到本次调用点。多次合并运行同一段源码无法覆盖这条路径。
- 已验证的递归类型通过 `result` 指回当前形状。复制 AST 和为 worker 计算键时，
  只沿当前路径查找祖先，复制到新 arena 后要重建引用。宿主计数若仍把它当树，
  在 worker 执行前就会栈溢出。`test_script_worker_pool` 对两份独立 AST 验证一次
  编译、一次命中，`test_script_host_module` 在 6 和 7 个节点的限额两侧验证计数。
  两个目标在普通和 ASan 构建下均通过。
- Windows LLVM-MinGW 的 `slate test --preset tests` 和 `slate test --preset asan-tests`
  均通过 63/63，ASan 使用 `ASAN_OPTIONS=detect_leaks=0:halt_on_error=1`。
  `slate build --preset release` 和 `slate test --preset wasm-tests --label wasm` 通过。

## Promise 构造、回调和长时复用

- 若连续调用异步执行器后在任务容量附近报满，检查执行器自身返回的私有句柄。
  用户只能消费构造器的结果，调度器要自动回收执行器任务。未完成时抛出的错误
  会拒绝构造器结果。`test_script_task` 在容量 4 下连续执行同一计划 128 次。
- `resolve(x)` 之后立即调用 `Promise.race([p, 7])` 应能观察已完成的普通值。
  待定任务只保留槽位，第一次完成直接发布普通值。接管运行中的任务时才调度等待，
  接管前沿依赖检查环。取消和重复完成不应重用已释放的任务编号。
- 若跨程序的 `then<T>` 接受错误类型，分别检查回调的泛型实参和最终值的类型约束。
  提交时把具体类型与位置复制到任务内存池，在消费源句柄或调用执行器前检查配额。
  直接对最终值检查也覆盖省略成功回调和传 `null` 的情况。`test_script_task` 在
  释放编译计划后再完成递归记录和嵌套任务，并验证 96 KiB 配额失败后仍能使用原句柄。
- Windows x64、LLVM-MinGW 的 `bench_script_ast` 用同一组脚本交替运行两个构建 20 轮。
  对照版本用脚本闭包检查构造结果和转发带类型回调，改动后由任务保存类型并直接调用。
  表中时间为公开 `exec` 每次执行 64 项的毫秒中位数。下降比例按
  `1 − median(新耗时 / 旧耗时)` 逐对计算。每次测量 100 次，预热 5 次。

| 工作负载 | 对照 ms | 改动后 ms | 配对耗时下降 | 更快轮数 |
|---|---:|---:|---:|---:|
| Promise Construction | 0.8730 | 0.7647 | 13.1% | 20/20 |
| Deferred Promise | 1.1257 | 0.9328 | 15.7% | 20/20 |
| Typed Promise Chain | 1.6776 | 1.2177 | 28.0% | 20/20 |
| Promise Chain | 1.1200 | 1.1130 | 0.8% | 13/20 |

对照组还包括 1,000 个元素的 `Explicit Array Results`，配对耗时增加 0.5%。
两版合计 200 次工作负载结果都与独立参考值相符。四个入口共 800 组
`context_bytes` 在预热与结束时相同。测量范围是 AST 实现的这次局部改动，
无法推算历史 MIR-JIT 的相对速度、进程总内存或任意时长的稳定性。

## 传统循环的捕获与更新

- 同一个 `for` 初始化列表的名称要一起保留，再从左到右求初始值。第一个条件判断前
  就需要分离已经被初始化表达式捕获的 `let`。普通解释器和生成器共用
  `eval_for_bindings`，以免恢复后在错误的迭代上执行更新。
- 未捕获局部变量时，按声明列表逐个查表不会产生新绑定。`share_binding` 在把任意
  局部变量提升到共享槽时设置作用域标志。没有提升记录才可以省略本轮查表。
  标志在该作用域的剩余时间一直有效，所以后续仍按原规则检查每个名字。
  `test_script_ast` 同时覆盖初始化时、普通循环中途和生成器恢复后的首次捕获。
- 在 LLVM-MinGW 的 `Loop Binding Pair` 中对比有无这项检查的两个构建，每次
  10,000 轮循环，预热 3 次后测量 50 次。交替对照 20 轮，公开 `exec` 每次耗时
  中位数从 5.166 ms 到 4.860 ms，配对耗时下降 3.9%，17 轮更快。`Closure Updates`
  在相同入口有 13 轮更快。不能据此推断每一种闭包负载都会加速。

## Windows x64 上的完整基准和持续运行

两套工具链各通过 4/4 个基准目标。用 `slate test --preset benchmarks --label benchmark`
或在下文的 MSVC 环境中执行
`slate test --preset benchmarks-msvc --build-dir out/msvc-benchmarks-qualification --label benchmark`。
每套完整的 `bench_script_ast` 在 48 个工作负载上计时执行 504,080 次、
冷准备 1,440 次。每个负载使用相互独立的上下文轮换四个入口。
每批检查参考结果，192 组上下文的预热和结束字节数一致，结束时活动任务和任务字节均为零。
以下是完整套件中每次 `toad_script_exec` 的平均耗时，计划编译在计时区间外。

| 工作负载 | LLVM-MinGW | MSVC |
|---|---:|---:|
| 短算式 | 0.419 µs | 0.526 µs |
| 10 万次数值累加 | 27.965 ms | 36.986 ms |
| 10 万次继承方法调用 | 115.231 ms | 153.775 ms |
| 1,000 个宿主输入，声明、筛选、映射和归约 | 0.840 ms | 1.063 ms |
| 64 次 `then<number>(id)` | 1.148 ms | 1.268 ms |

另用 LLVM-MinGW 分别按名称过滤基准，在独立进程中交替测量 20 轮，每轮交换启动顺序。
对照是改动前用闭包校验和转发 Promise 的本地 AST 构建。新版同时包含直接调度、
宿主输入声明和循环捕获优化。各次 `then` 均单独等待。
按上文同一配对公式，`exec` 的泛型回调、构造、延后完成
分别节省 26.8%、11.5%、15.2% 的时间，均为 20 轮更快。双变量循环节省 2.8%。
`then(id)` 普通回调耗时增加 2.9%（7 轮更快），显式数组结果增加 1.1%（8 轮更快）。
280 次负载检查均符合参考值。分项进程的分配历史和完整套件不同，应在同一测量方式内比较。

短命进程另用 PowerShell 7.5 的 `Process.Start` 和 `WaitForExit` 测量 Release CLI。
每次启动新进程，重定向输出，核对退出码为零、标准错误为空、输出为 `42`。
每个命令预热 5 次，再交替测量 50 轮，P95 取升序第 48 个值。
下表包含启动、加载库、解析、执行、输出及退出时间，系统文件缓存已预热。

| 命令 | LLVM-MinGW 中位数 / P95 | MSVC 中位数 / P95 |
|---|---:|---:|
| `toad --eval 'print(42);'` | 15.62 / 20.70 ms | 15.21 / 18.72 ms |
| `toad --file examples/typed_pipeline.toad` | 17.36 / 27.61 ms | 16.41 / 20.68 ms |

持续运行用 LLVM-MinGW 的
`bench_script_ast.exe --filter "Typed Session Reuse" --iterations 2500000`。
四个入口各自预热 16 次，再各计时 250 万次，进程共用时 558.035 秒。
`run`、`run_jit`、`exec_ast` 和 `exec` 每次平均耗时分别为 58.304、57.630、
52.292 和 54.974 µs。`exec` 的 P95 为 59.384 µs，样本是每批 25,000 次的
平均耗时。400 批结果均为 42，每批结束时活动任务数和任务字节均为零，
前三个入口的 `context_bytes` 保持 56,875，`exec` 保持 19,604。

从另一个进程每秒读取一次 Windows 的 `PrivateMemorySize64`、`WorkingSet64`
和 `HandleCount`。549 个样本的私有内存范围是 2.867 到 2.969 MiB，
首尾各 10 个采样的中位数为 2.969 和 2.867 MiB。工作集范围是 2.422 到 7.574 MiB，
句柄数始终为 123。采样会漏掉瞬时峰值。该结果仅覆盖这段脚本和这次运行时长，
不能据此承诺内存安全、无泄漏或多日运行的稳定性。

## Windows 双工具链的 AST 验证

- 当 `tests-msvc` 的 doctor 报缺少 `TURBOSCRIPT_MSVC_SALTS_BASE_ROOT` 时，
  检查是否只恢复了 LLVM-MinGW。此次用 `slate exec sync-deps -- --local --rid windows-x64 --profile windows-msvc-x64 --destination build/dependencies-msvc-0.1.17 --output-env build/msvc-environment-0.1.17.json`
  单独恢复了匹配 `x64-windows` 的已锁定依赖。在当前进程中按 `.env.example`
  为回执里的 SDK 根目录和 `VCPKG_INSTALLED_DIR` 加上 `TURBOSCRIPT_MSVC_` 前缀，
  同步使用本次恢复的 `TURBOSCRIPT_RE2C_ROOT` 和各工具的 `bin` 路径。
  不需要覆盖机器上现有的 LLVM-MinGW 设置。SDK 版本变化时选用新的恢复和构建目录。
- MSVC 包含 Windows SDK 头文件后，局部标识符 `small` 可能被宏替换成类型关键字。
  处理调用参数时用 `use_inline_args` 表达缓冲区选择。MSVC 19.44 下
  `slate doctor --preset tests-msvc --build-dir out/msvc-qualification` 通过。
  同一目录的 `slate test --preset tests-msvc --build-dir out/msvc-qualification` 通过
  63/63，`slate build --preset release-msvc --build-dir out/msvc-release-qualification` 成功。
- `declare const` 在类型检查时为已有绑定声明输入契约。变量读取可能发生在缓存计划、
  逃逸函数、生成器或 CFlow 数值源中。CFlow 直接读变量表，物化前也要检查声明。
  区分声明与引用，避免把 `let copy = input` 错当成只读声明。`test_script_ast`
  验证多上下文重用、跨程序读取和常量写入，`test_script_cflow_runtime` 验证元组长度改变后
  不能提交错误的结果。两项在 LLVM-MinGW、ASan 和 MSVC 下均通过。
- 两套 Release CLI 各运行了 78 个选定的中英文文档片段和 9 份离线示例，均成功。
  `examples/typed_pipeline.toad` 输出 42。两套基准程序的 `--iterations` 均接受 5 组
  有效参数，13 组无效参数以状态码 2 退出，无匹配的过滤条件以状态码 1 退出。

## 浏览器数值 AOT

生成 C 时，MIR 的 `MIR_LABEL` 指令报告 `nops == 0`，但标签编号放在
`ops[0]`。按普通操作数个数校验会让含循环的函数在 C 输出前失败。
标签分支与标签定义现在读取同一编号。浏览器调用可传入 NaN，有序比较
的假分支须先求比较结果，再按结果跳转，避免把 `!(x <= y)` 降为
`x > y` 后在 NaN 输入上继续循环。

验证通过 `slate test --preset wasm-tests --label wasm`，覆盖循环、
NaN、精度、数学导入和编译失败路径。Windows LLVM-MinGW 和 MSVC 各有
64 个正式原生目标返回成功。使用无头 Chrome 从本地 HTTP 加载
`browser_numeric.wasm`，`sum_squares(4)` 在页面上显示 `30`。

发布流水线在 Linux 构建任务生成 `toad-<version>-browser-wasm.tar.gz`。
`slate exec` 在项目根目录运行 host tool，从子目录打包时应传入生成 C
和 Wasm 的绝对路径，否则 Clang 会从项目根查找相对输入。本机用安装后的
Windows Release CLI 执行相同打包步骤，再执行解包、Node 导出检查和
SHA-256 校验。将预期 commit 改为错误值时，归档检查返回非零。

`v0.1.6` 的浏览器 Wasm 作为补充附件发布，使用原标签提交
`40b1247` 加随包源码补丁构建。补丁应用后的 Git tree 为
`3bc750319e0268434938acc552db9d4a470a4ae6`。从源码快照运行 Wasm
回归和 Release 安装，再从归档执行 `sum_squares(4)`。发布后回下载
`.tar.gz` 和独立 `.sha256`，通过 `sha256sum --check`。
Windows 生成校验文件时使用 LF，否则校验器会把 CR 当成文件名的一部分。

## 2026-12-04 语言级 async

Pratt 前端把 `async func` 的函数体保留为 Task 回调。首次验证发现，
匿名异步函数的闭包快照缺少上下文函数注册表，表现为调用时找不到
`@async.submit`。异步函数快照现在通过根环境访问提交入口。
回调及其派生闭包和类方法的语法由对应闭包 arena 持有，便于任务槽
在 `await` 消费后立即回收。顶层等待以 executor finalizer 为完成边界。

验证使用 `slate test --preset tests --build-dir build/review-alias-removal`，
64 个正式目标通过。`asan-tests` 的 `test_script_ast` 使用
`build/review-async-asan`，366 项、2758 个断言通过。Windows 运行时使用
LLVM-MinGW 的 `bin` 目录和 `ASAN_OPTIONS=detect_leaks=0:halt_on_error=1`。
旧的 `test_engine_optimizations` 遇到错误只打印提示，`main` 固定退出 0。
用 `slate test --preset debug-tests --filter test_engine_optimizations` 复现，
在 LLDB 中观察两条失败条件。用例 7 已捕获异常，`result` 为
`TOAD_VAL_INTEGER(42)`，控制流恢复到 `NORMAL`。用例 8 的 `z` 为
`TOAD_VAL_INTEGER(50)`，向量索引结果为 `TOAD_VAL_NUMBER(2.0)`。
两个旧检查都把整数结果当成浮点结果。`test_simple_opt` 也把整数
42 的联合体内容当作 double 读取。两套测试现按值类型读取对应成员，
并由 TinyTest 把断言失败传到进程退出码。Windows LLVM-MinGW 和 MSVC
的正式测试各通过 64 个目标。用 LLDB 在 Debug 测试进程内把 `42`
改成 `41` 后，TinyTest 报告断言失败，进程退出码为 `1`。

## 2026-12-04 Worker 阶段四：异步资源边界与递归防护

Host/Worker 的 MIR 降低路径使用预算化安全点；独立 MIR 保留普通数值调用和
高阶函数特化，但递归目标改走受保护的运行时分发。量化套件新增直接递归、
高阶函数递归及互递归回归，Worker 初始化沿用 32 层递归上限。Worker dispatch
在批量分片未完成时重新取得池锁，修复关闭期间继续循环导致的
`platform_mutex_unlock` 快速失败；文件源读取在 `size + 1` 前检查 `SIZE_MAX`。

Worker AST/传输边界现在拒绝空字符串数据、空列表项、空 map key 及空输入输出
指针，并新增 malformed AST 回归，避免在深拷贝前解引用不完整结构。Worker 模块
路径解析语义保持不变。

递归下降解析器的字符串、参数、接口和 switch/容器计数在 `SIZE_MAX` 边界提前
失败；运行时 spread 参数数组在加法、扩容和元素乘法处同样 fail fast，避免极端
原生值把容量计算绕回小整数。Engine 普通与 ASan 各为 148/1473，Syntax 各为
16/116。

随后又收紧 Engine 公共运行时的计数扩容边界：释放去重集合、模块注册表、
数值参数和成员调用参数、闭包自由变量收集、typed-array/vector 转换现在统一
检查加法/乘法溢出；注册原生函数和向量分配在 OOM 时不再解引用空指针。正常
输入的行为不变，极端宿主计数改为失败返回或保留原状态。

异步数值入口现在严格要求 `double < 2^64`，不再用会舍入到 `2^64` 的
`(double)UINT64_MAX` 作上界；Task/Timer ID 在 `INT64_MAX` 处先归零再递增，
避免有符号溢出。插件路径拼接、DataBind token key 和 workspace 预算也在加法/
乘法前检查边界。

验证证据：LLVM-MinGW Release `slate test --preset tests --build-dir
out/worker-host-runtimecall-llvm` 的 64 个正式目标全部通过；Worker 为 29/322，
量化为 37/168。ASan 在将 LLVM-MinGW `bin` 加入 PATH、设置
`ASAN_OPTIONS=detect_leaks=0:halt_on_error=1` 后，64 个正式目标全部通过；Worker
29/322、量化 37/168，未报告 ASan 越界或 UAF。未将首次缺少运行库 PATH 的
`0xC0000135` 运行器失败误记为测试失败。Parser/Engine 容量边界和上述公共
运行时扩容改动完成后，Engine 普通/ASan 仍为 148/1473，Syntax 为 16/116；
随后普通与 ASan 正式矩阵均重新执行，均为 64/64 目标通过。
新增的 Task 回归为 5/27、Timer 为 6/104；插件加载器正式布局测试随矩阵通过。

## 2026-12-04 Worker 阶段三

同一个 Host 模块允许在所属 Worker 线程内创建多个独立实例。缓存查找同时比较内容哈希
和完整源码或 AST 键，源代码改动及运算符变更会触发重新编译。批量结果由最后一个分片
移交。解除最后一个分片的读权限前，不能释放输入向量快照和函数 AST。

Windows LLVM-MinGW Release CLI 验算 600 个输入 `0..599`，每项调用同一个
JIT 函数 `twice(x) = x * 2`，三个方案都输出 `359400`。各预热一次后交错采样
七次，墙钟中位数为阶段二逐项提交 1112.93 ms、阶段三逐项提交 143.23 ms、
阶段三 `worker.map` 66.25 ms。计时包含 CLI 启动和结果求和。对照目录分别为
`out/frontend-pratt-stage` 和 `out/worker-phase3-sdk`。

## 2026-12-04 Worker 阶段二

Task 身份保存在 shard 线程的 TLS 中。协程挂起前清空当前 Task 指针，
恢复时用原 Task 恢复 TLS，再重新获取环境锁。Worker 等待复用 Task 的取消登记。
Worker 完成与 Task 取消可能同时尝试唤醒同一个 Executor await，结果由第一个完成
信号决定，Worker 槽位的消费或解绑由恢复后的 Task 负责。

计时器回调使用共享根环境。需要等待 Worker 时，将 join 交给 Task，以便等待期间
根环境保持可供其他调用使用。

LLVM-MinGW 和 MSVC 的正式测试各通过 64 项，Worker 套件各重复运行 30 次。
Release SDK 安装后运行脚本用法中的命名函数示例，输出 `42`。

## 2026-12-04 Worker 阶段一

内部 Worker 通过同步 Host 模块和实例接口运行。Host 编译结果的解析失败消息
只包含通用描述，详细的 Pratt 诊断位于同一线程的上下文错误缓冲。发布 Worker
结果时在模块清理前复制结构化状态及详细消息。测试覆盖出错行列和缺失操作数。

LLVM-MinGW 与 MSVC 的正式测试各通过 64 项。两套构建中的 Worker 套件各重复
运行 40 次。Release SDK 安装成功。

## 2026-12-04 递归下降与 Pratt 前端切换

移除 Lemon 生成目标后，若 `test_engine` 链接时报 `toadParseAlloc`、
`toadParse` 或 `toadParseFree` 未定义，检查测试是否仍在驱动旧 parser。
块内语法错误改由正式入口 `toad_parse_ext` 验证，检查首个错误的位置和
缺少的语法成分。

旧 SDK 的 `<toad/grammar.h>` 仍包含 `toad/detail/grammar_gen.h`。84 个
token 数字随源码头文件安装。使用新的 `--build-dir` 运行测试和安装，
避免旧构建目录里的生成头掩盖 SDK 安装问题。LLVM-MinGW 和 MSVC 正式测试
各通过 63 项，Release 安装后的 token 头与源码文件摘要一致。

## 2026-12-04 直接导入上游 Slate SDK

Slate 0.1.26 从 CHttp 0.2.3 及其配套 SDK 导入发布的 `pkg.json`。源码构建通过 `third_party/module.json` 加载 CNet 和 CHttp，源码与安装包共用 `third_party/sdk-dependencies.json` 中的 SaltsBase、CMeta 和 SaltsUtils 依赖声明。

已用 `slate exec sync-deps` 恢复并校验 Windows LLVM-MinGW 和 MSVC x64 发布资产。新版 CMeta 发布清单的 `name` 为 `CMeta`，CHttp 发布清单使用 `build_system` 和 `slate_package` 字段。包元数据要求明确的依赖版本。LLVM-MinGW 和 Android 的工具链运行库取自 SaltsBase SDK，编译器与 SDK 各提供一份同名运行库时 Slate 会拒绝安装。

SaltsBase 0.1.17 在 `coro/coro_executor.h` 声明执行器，并将其实现并入 `salts`。DataBind 的共享库链接边界要求 Script 和生成的插件夹具显式链接各自直接调用的 CSerde、CMeta 和 Salts API。

`slate test --preset tests` 和 `slate test --preset tests-msvc` 各通过 63 项测试。`slate install --components runtime,dev` 在 `release` 和 `release-msvc` 均成功，两套安装包都通过 `share/Toad/module.json` 导入并运行了仓库既有的 `example_native_modules` 测试。`slate exec test-sync-deps` 通过 8 项测试。

## 2026-12-02 Slate SDK 安装与下游导入

- Slate 0.1.21 会为带 `install` 的库生成自包含 SDK 元数据。Toad 的拆分依赖
  由各自的发布 SDK 提供，因此开发组件安装报上游 include 路径缺少安装映射。
  现在由 `toad` 目标安装头文件、语法生成头和 `share/Toad/module.json`。
  下游清单复用源码构建的 SaltsBase、CMeta 和 SaltsUtils 依赖声明。Slate 0.1.19
  的 `libraries` 使用相对或绝对字面路径。
- 安装检查使用 `slate install --preset release --components runtime,dev`，
  MSVC 使用 `release-msvc`。Windows LLVM-MinGW 和 MSVC 各通过 63 项正式测试。
  LLVM-MinGW 的 4 项基准通过。由旧测试树与 Slate 注册表比对的 67 个测试名一致。
  用解包后的 LLVM-MinGW SDK 与安装后的 MSVC SDK 分别运行既有引擎、语法和
  C/C++ 插件示例，均为 3/3 通过。Windows LLVM-MinGW 共享库与 0.1.3 发布包的
  69 个导出符号一致。当前 LLVM-MinGW 链接入口使用 `toad_script.dll`。
- `verify-deps --check-installed` 以 `TURBOSCRIPT_RE2C_ROOT` 为 re2c 的事实源，
  与 Slate lexer 任务一致。本机已有 vcpkg-cache 检出含本地改动，用独立的干净
  v0.1.3 检出与当前 `gh` 会话提供的 `GITHUB_TOKEN` 验证了精确依赖恢复。

## Slate 的插件布局与 MSVC C++ 示例

- Slate 在 `bin` 的同级目录 `plugins` 生成插件。Slate 编译插件加载器时
  指定执行文件相对目录，正式加载器测试继续验证传统目录、显式安装根和
  当前目录拒绝规则。测试夹具按各自角色放入独立的运行目录。
- CMeta 0.1.7 的推导类型宏依赖 C11 `_Generic`。在 C++17 示例里使用
  显式 descriptor、carrier 和 result flags，可由 MSVC 编译并保留原有
  CMeta 函数元数据。
- CFlow 基准的短采样在 Windows 上可能全部落在同一个 `clock()`
  刻度内，导致计算正确仍退出。计时改用 Salts 的 `hrtime()`，
  保留数据校验和迭代次数。该数值现在表示单调时钟的经过时间。
  Slate 将基准放在独立 preset，对应 CMake 的 BUILD_BENCHMARK 开关。
- 示例目标（`examples/native_modules` 中的 `example_*`）与测试专用静态库（`toad_script_lib`、`toad_net_plugin_lib`）在 `module.json` 中标记 `"testOnly": true`，使 `slate install --preset release` 仅导出正式 SDK / 运行时产物而不带入示例与测试静态库，同时 `slate test --preset tests` 仍完整运行全部 63 项测试。

- **后续升级（Slate `exec` / `envPrepend` / `copy_if_different`）**：
  - 随着 `qigao/slates-build` `v0.1.17` 发布并新增 `slate exec`（仅加载 `slate.json` 与 `.env`，不加载 `modules` 也不探测编译器）、`HostTool` `envPrepend`/`variants`/`tool`/`steps`/`description` 以及 `copy_if_different` 内置任务，移除了过渡性子项目 `slates/slate.json` 与 `slates/tools/module.json`，统一通过根 `slate.json` + `slates/Tools.json` 提供 `slate exec sync-deps / sync-repos / verify-deps / test-sync-deps / test-tools`；`salts-idlc` / `msvc-salts-idlc` 改用原生 `envPrepend` 替代 `cmake -E env --modify`；`engine/module.json` 的 `grammar_input` 改用 `copy_if_different`；`.github/workflows/native-sdk-release.yml` 已同步升级至 `SLATE_VERSION=0.1.17`。

  - 随后在 `qigao/slates-build` `v0.1.19` 补齐 `slate fs pack/unpack`（`.zip`/`.tar.gz`/`.tar`，无 `zstd.h` 依赖）并移除 `install.cmakeTarget` 与 CMake 后，本仓库彻底删除全部 `CMakeLists.txt`、`CMakePresets.json`、`CMakeOptions.cmake`、`cmake/` 及 `.cmake` 测试/导出脚本：原 `PluginLoaderLayout.cmake`、`verify_cli_errors.cmake`、`ToadExports.cmake` 全部改写为 Python 脚本，`cmake/ci/*` 与 `cmake/dependencies/*` 迁入 `slates/`，CI 升级至 `SLATE_VERSION=0.1.19` 并使用 `slate fs pack` 生成 `.tar.gz` 发布包。

## 2026-11-30：CI chttp 404 修复与 Slate 外部依赖同步工具子项目

- **触发条件**：GitHub Actions 运行 `45101290419` 在全部 4 个平台失败于 `restore-native-sdks.py:139`：`gh api repos/qigao/chttp/actions/runs/43581831745` 返回 HTTP 404。
- **原因**：`chttp 0.1.0` 恢复逻辑查询了跨仓库的实时 GitHub Actions run ID，该历史运行记录已被清理/失效；而同脚本中的 `salts-base`/`cmeta` 仅校对 Release manifest 与 GitHub Release 资产的 `sizeBytes` + `sha256` 摘要，不依赖易失的 Actions run API。
- **Slate 工具子项目约束**：
  1. Slate `add_module()` 会立即校验所有已加载模块的 `requiredIncludeDirs`，因此根 `slate.json` 在 SDK 尚未同步前无法执行同步目标；采用独立子项目 `slates/slate.json`（`--root slates`，`buildDir: "../build/slate-tools"`）可避开 `third_party` 依赖且满足 `preset.c` 的 `include` 目录边界检查，零重复复用 `slates/Platforms.json` 与 `slates/Tools.json`。
  2. Slate 中同名的 `module` 目标优先级高于 `tools.<name>`，若 `header_only` 目标与工具同名会报 `test tool ... must be a host-runnable executable`；因此工具命名为 `deps-sync`，目标命名为 `sync-deps`、`sync-repos`、`verify-deps`、`test-sync-deps`。
- **解决与验证**：新增声明式清单 `slates/ExternalDeps.json` 与 `slates/scripts/sync_deps.py`（移除失效的 `chttp` `/actions/runs/{id}` 查询，保留 schema/repo/version/commit-source/asset/sizeBytes/SHA-256 及依赖集合校验），由 `cmake/ci/restore-native-sdks.{py,ps1}` 委托调用并接入 `.github/workflows/native-sdk-release.yml`。已验证：`test_sync_deps.py` 8/8、`test_github_packages.py` 7/7、实时 `qigao/chttp v0.1.0` 全 4 平台 manifest 校验、`slate doctor/test --root slates`、`actionlint` 0 错误及根项目 `slate test --preset tests`。

## 2026-11-14：按用户授权重启 Toad 0.1.0 发布系列

- **明确授权**：用户要求推送全部改动并发布，随后要求删除本仓库历史 releases/packages，
  从 v0.1.0 开始。操作范围是 qigao/TurboScript；保留其他项目、共享上游及 Git 提交历史。
- **发布清单**：GitHub 上有八个历史 Release（3.0.2 至 3.0.10 的实际已发布版本）和
  关联本仓库的 TurboScript.Native 包（八个版本）。已核对其他 package types，未发现
  其他关联包；精确 inventory 保存在忽略目录 build/release-0.1.0/retirement-inventory.json。
  清理安排在新源码资格化后、新版公开发布前，按已核对的 release/package 身份操作。
- **版本与名称**：CMake、公开 script.h、vcpkg manifest、NuGet 元数据统一到 0.1.0，
  新包为 Toad.Native；Native ABI epoch 保持现有值，不引入版本分发或兼容别名。
- **CI 迁移**：旧 workflow 引用已删除的独立 host-abi/sdk-smoke 工程和失效 presets。
  现在统一使用现有 ci presets、精确发布 SDK 恢复和完整 build graph；Windows
  LLVM-MinGW x64、Linux Clang x64、macOS Clang arm64 执行完整 CTest，Android
  arm64 执行交叉构建、安装及 ELF LOAD 16 KiB 对齐检查。没有改 presets 或新增项目
  开关；旧的不可执行 sanitizer jobs 不作为本次 sanitizer 资格化声明。
- **产物与不可变性**：CI 生成四个平台 archive、Toad.Native nupkg、SHA256SUMS，
  每个 SDK 含版本、source commit、producer run、profile、上游版本清单。tag 发布只
  使用通过本次 CI 的产物；不覆盖旧版本或使用 skip-duplicate/clobber 掩盖冲突。
- **本地验证**：actionlint 通过，五处版本及 PackageId 一致性检查通过。
  本机以新版本执行 ci-llvm-mingw-x64-release-user 的 fresh configure、完整 build、
  59/59 CTest、install 均通过；日志在 build/release-0.1.0/。远端结果发布后另行记录。
- **远端环境修复**：首轮 43600274695 的 Linux/macOS/Android 成功；Windows
  compiler root 为 `D:\a\_temp\...`，当前 runner CMake 4.4 写 RC compiler 文件时
  把 `\a` 当作非法转义。仅在 workflow 的 compiler 环境输入边界统一为 `/`，
  不改 presets、编译器或发布 SDK。修复后重新执行完整平台矩阵。
- **正式发布结果**：master 资格化运行 `43600628510` 全部成功后，annotated tag
  `v0.1.0` 指向 `6968c876b62005d64cb1225295ac9b5faa06ddcd`。tag producer
  [43600948801](https://github.com/qigao/TurboScript/actions/runs/43600948801)
  的四个平台、pack、publish 全部成功。历史八个 Releases/附件及 TurboScript.Native
  的八个版本已删除并复查为空；其后仅发布
  [Toad 0.1.0](https://github.com/qigao/TurboScript/releases/tag/v0.1.0) 和 public
  [Toad.Native 0.1.0](https://github.com/users/qigao/packages/nuget/package/Toad.Native)。
  下载公开资产后核对全部六个文件的大小、GitHub SHA-256、SHA256SUMS，四个平台
  archive 的版本/源码/producer/profile、公开头文件，以及 nupkg 内相同 SDK manifest
  均一致。核验回执在忽略目录 build/release-0.1.0/publish-result.json。

## 2026-11-14：Cron 移除后完成 LLVM-MinGW 构建与正式回归

- **用户授权与范围**：TurboDB 暂不启用；删除 fuzzy，取代此前 TRE → PCRE2
  迁移计划；Lemon/re2c 使用 vcpkg-cache 宿主工具；随后用户移除 Cron 并要求继续。
  当前 modules 目录只装配 net/fin，不恢复已删除的其他模块。
- **环境事实**：最初 compiler 展开为 `/bin/...` 是 shell 未加载
  `LLVM_MINGW_ROOT`。本机 `C:/tools/llvm-mingw` 为 LLVM-MinGW 20261020 / Clang
  23.1.4，与发布 compiler contract 匹配。`.env` 保留用户 compiler root 和凭据，
  SDK 与 cache 根统一为 LLVM-MinGW 及 `qigao-x64-windows-llvm-mingw`。
  `restore-native-sdks.ps1 -Local -Profile windows-llvm-mingw-x64` 只加载构建字段，
  成功恢复后向同一 shell 导出 SDK 根及运行库 PATH；不让 CMake 隐式读 `.env`。
  共享 vcpkg-cache helper 要求父环境 token；本地可先执行 `$env:GITHUB_TOKEN = gh auth token`。
- **发布依赖**：vcpkg-cache 0.1.3 / Base 0.1.8 / CMeta 0.1.7 / Utils 0.1.4 /
  CNet 0.1.12 / CHttp 0.1.0。原始 TAR/宿主工具均按既有入口恢复，不修改发布 SDK。
  MIR 已在该 cache 的 `share/MIR` 安装，根 CMake 按 http-services 的契约加入
  选定 preinstalled triplet prefix；无需重新安装 MIR 或新增配置变量。
- **删除**：fuzzy 的六个文件、装配、安装 target、TRE 依赖和相关 API 文档已移除；
  不新增 PCRE2 实现或兼容 API。TurboDB 不参与两个恢复入口及 CI 默认发布依赖。
  Cron 的 include/link 已由用户删除，本轮移除 timer 中的 Cron kind、表达式、
  墙钟路径、函数实现和注册；保留 after/every、现有有界槽位、closure retain/release
  及 executor 取消/关闭协议，并在正式 timer suite 验证删除 API 后的拒绝行为。
  Base 0.1.8 原 Cron 导出目录错误未修改，现在已无该消费依赖。
- **生成工具**：`cmake/FindTools.cmake` 从 `RE2C_ROOT/bin`、`LEMON_ROOT/bin`
  必需查找宿主程序；`LEMPAR` 必需来自 `LEMON_ROOT/share/lemon/lempar.c`。
  原生/交叉构建不再要求 in-tree lemon target 或旧 template 路径。Engine 的生成
  规则显式依赖程序、grammar、SDK template；实际 parser/lexer 生成及静态库链接已通过。
- **fin 合并修复**：补齐 universe bindings 公开声明 include，删除三个对已不存在且
  无实际用途的 ts_internal.h include，修复 ts.h/fin.h 重复 guard。TA/TS 源码仍归
  fin；五个测试迁至 fin/test 并正式注册。静态 fin 不再包含测试和多个 DSO 入口，
  各自入口组成 fin/ta/ts 插件，保留既有脚本模块名及相关测试行为。
- **MIR 合并修复（HIGH，事实）**：当前合并残留旧 exprtk/turbo_script 标识符、
  重复函数片段和错误的 managed-value helper 声明，且重新混入已移除的容器裸指针
  cache。对照仓库 `e2e0aa3` 的原修复，保留当前命名和 SDK API，恢复参数寄存器
  bound_reg、三参数 value helper 声明、按当前环境值访问容器与索引边界校验。
  删除无调用的旧指针 helper/结构。已有 MIR/OOP/host 生命周期及 slot 状态回归通过。
- **Windows 加载（HIGH，事实）**：RPC 的 `interface` 宏在显式 windows.h include
  后污染 CMeta 字段；仅在 loader 的该平台 include 边界解除宏。net.dll 已存在时，
  CMeta 的 `LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS`
  不从 PATH 找 CHttp/CNet DLL；按 `TARGET_RUNTIME_DLLS` 在构建及安装时把确切
  target 依赖放在插件旁边，保留加载策略，不添加 cwd/PATH 插件搜索。
- **正式验证**：`cmake --fresh --preset llvm-mingw-x64-release-user` 配置/生成成功；
  `cmake --build --preset llvm-mingw-x64-release-user --parallel 3` 完整 Release 图通过。
  `cmake --fresh --preset native-release-user`、完整 build 图通过；
  `ctest --preset native-release-user --output-on-failure --timeout 45` 为 **59/59 通过**。
  `cmake --build --preset install-native-release-user --parallel 3` 通过，插件运行库已
  安装到 stage/bin/plugins。`python cmake/ci/test_github_packages.py` 为 **7/7 通过**。
  日志在忽略目录 `build/mingw-environment/`：configure-tests.log、build-tests.log、
  ctest-full.log、install.log、build-release-final.log。CodeGraph sync 成功。
- **验证边界**：本轮只资格化本机 Windows LLVM-MinGW Release；未重跑其他平台、
  sanitizer 或远端 CI。未创建独立 consumer/smoke 工程。旧源码字符串扫描测试已移除，
  managed slot 的正式 C 运行时测试继续执行。未宣称发布了新的 Toad 版本。
- **工作区边界**：保留用户已有 staged/unstaged 改动；本轮不提交、不覆盖 presets、
  CMakeOptions、CmakeUtils、Sanitizers、WithVs 或 manifest，不新增项目功能开关。


## 2026-11-14：CMeta 0.1.7 正式发布，Toad 已恢复匹配的发布 SDK

- **授权与发布**：用户明确要求发布 CMeta。源提交
  `7e8740777c0dc6caa6a00c23244520f8e11ab28a` 已推送到 CMeta master，
  源 tree 为 `00586a9aa0d15a6099c0a317e95792234fe2b63f`。
  已同步 CMeta 的 Base 0.1.8 / CNet 0.1.12 / 固定 CNet 源码 ref CI 变量。
  精确源码 CI `43589164253` 的十个平台及聚合结果全部成功。
- **发布产物**：正式稳定版 https://github.com/qigao/cmeta/releases/tag/v0.1.7
  已于 `2026-11-14T11:28:19Z` 发布。十个 SDK TAR 均为同一 CI 的原始字节，
  未重建、未重新打包；另附 release manifest 与 SHA256SUMS，共 12 个资产。
  发布前逐个核对原始 producer ZIP digest、TAR digest、SDK 版本、Base 依赖记录
  及原生 JUnit；草稿上传后再次比对全部资产大小/SHA-256，公开后复核 tag
  指向上述精确源提交。未修改旧的 v0.1.6 标签、资产或安装配置。
- **测试证据**：八个平台的原生完整 CTest graph 全部通过，包含 Linux TSAN；
  Windows 两平台各 120 项，Linux/macOS 六平台各 118 项。
  Android ARM64/x64 为交叉构建及安装验收，无设备运行声明。
  Android CMeta SDK 仅含静态 archive，没有最终共享 ELF；16 KiB PT_LOAD
  对齐应由最终消费方链接/安装验收，发布说明未声称这些 archive 具备共享 ELF 对齐。
- **Toad 接入**：`.env.example`、忽略的 `.env`、现有七个同名 CI 版本变量已
  同步为 cache 0.1.3、Base 0.1.8、CMeta 0.1.7、Utils 0.1.4、CNet 0.1.12、
  CHttp 0.1.0、TurboDB 0.1.0。恢复器实际从正式发布资产恢复完整 Windows
  MSVC SDK 集合，CMeta 的新版本与 Base 精确约束检查通过，CHttp 的同 minor
  CMeta patch admission 通过。环境根来自本轮恢复结果，未指向本地 CMeta build。
  证据：`build/chttp-0.1.0-migration/restore-cmeta-0.1.7.log`。
- **平台名称**：CNet 0.1.12 的 release profile 仍使用 `linux-x64`、
  `linux-arm64`、`macos-arm64`、`windows-x64`；恢复器显式映射相应的
  Clang/LLVM-MinGW profile，MSVC/GCC/Android 保持原名，不猜测其他资产。
- **剩余阻塞（HIGH）**：在新 SDK 恢复后再次执行现有
  `./cmake/WithVs.cmd cmake --fresh --preset msvc-release-user`，仍在读取
  presets 时失败于 `Invalid "configurePreset": "ci-linux-sanitizer-user"`。
  日志为同目录 `configure-cmeta-0.1.7.log`。冻结文件未改；未绕过 preset，
  未继续 Toad build/CTest/install/package，也未触发或宣称 Toad CI 通过。
  CMeta/Base 组合和 qjs 的旧阻塞已解除。
- **范围**：CMeta 工作区在已发布 tag v0.1.7 上保持干净。Toad 的本地迁移改动
  继续保留，未因 CMeta 发布而提交、推送或发布 Toad。


## 2026-11-14：CMeta 0.1.7 已在本地验证 Base 0.1.8

- 用户明确授权升级 CMeta。在相邻 `C:/projects/cpp/turbonet/cmeta` 仓库的
  `upgrade/base-0.1.8-20261114` 分支准备 0.1.7，选择已发布 Base 0.1.8 与
  CNet 0.1.12。MSVC x64 的完整 configure/build、120/120 项正式 CTest、
  install 均通过；安装包精确要求 Base 0.1.8。详见该仓库 `HANDOFF.MD`。
- 未发布 0.1.7，因此 Toad 的 release-only 版本选择仍为 CMeta 0.1.6，
  不将 `.env` 指向未发布的本地 SDK，也不篡改旧 CMeta 发布资产。
- CHttp 0.1.0 的生产者使用 CMeta 0.1.6。恢复器改按 CMeta 既有
  `SameMinorVersion` 契约接纳用户明确选择的同 minor 新 patch；
  继续通过 CMeta 自己的发布清单强制 Base 精确一致，其他依赖约束保持。
  当前旧的 0.1.6/Base 0.1.8 不匹配组合仍会失败，未增加 fallback。
- 修正上一轮额外添加的 GmSSL 查找：当前项目和 CMeta 测试只消费共享 CNet，
  没有链接 `Salts::Crypto`，因此不应为未使用的导出目标引入其依赖查找。
  Toad 的 vcpkg manifest 保持原样。
- Toad 的完整构建仍受已记录的 preset 无效引用阻塞；新 SDK 的下游验证
  尚未执行。未更新远端 CI 变量、提交、推送或发布。


## 2026-11-14：接入 CHttp 0.1.0 发布 TAR，记录新的发布组合阻塞

- **发布事实**：`qigao/chttp` 的 `v0.1.0` 是重启版本序列的首个稳定版。
  SDK 为 profile-specific TAR，不再提供新的 `CHttp.Native` NuGet。
  发布源码为 `d35801162772118e3f9eee6040140c9f892947f1`，生产 CI 为
  `43581831745`；发布清单声明 Base 0.1.8、CMeta 0.1.6（source SDK）、
  CNet 0.1.12、Utils 0.1.4、vcpkg-cache 0.1.3。
  一手依据：https://github.com/qigao/chttp/releases/tag/v0.1.0
- **实现**：复用 `restore-native-sdks.py` 的 TAR 下载、摘要和回执流程，
  替换 CHttp 的旧 NuGet 调用，并核对 CHttp manifest、资产大小/SHA-256、
  对应生产 CI 的成功状态和源码提交、平台与依赖版本。
  CNet 使用新 `SaltsCNet` 包/资产布局，保留既有 `SALTSCORE_ROOT` 输入名；
  根 CMake 必需查找 `SaltsCNet`、显式查找其静态 Crypto 所需的 GmSSL。
  PowerShell 入口调用精确版本 Python 恢复器，支持现有调用方的 HostRid/Profile，
  本地只加载非密钥构建输入，完整成功后才导出恢复结果；错误保留非零退出码。
- **配置与环境**：`.env.example` 和忽略的本机 `.env` 已选择上述版本及本轮
  版本独立的 SDK/cache/tool 路径。未改凭据、vcpkg manifest、presets、
  CMakeOptions 或公共 CMake helper；28 个冻结文件 hash 与本轮操作前一致。
  当前版本选择是待验证组合，不能当成已可构建的 SDK 集合。
  未激活远端 CI 变量、触发 CI、发布包或修改上游 SDK。
- **已验证的恢复**：更新入口实际恢复了 Windows MSVC 的 Base/CMeta/Utils/CNet/CHttp
  资产、旧有 TurboDB/host tools 以及锁定的 vcpkg-cache。CHttp TAR 大小为
  3474944 bytes，SHA-256 为
  `565a977cd4dfc7b4e33547684338353b0b68afc75541ce85f0588b6dd0de6758`。
  初次资产恢复日志在 `build/chttp-0.1.0-migration/restore.log`；
  PowerShell 入口复用验证日志在同目录 `restore-wrapper.log`。
- **恢复阻塞（HIGH）**：进一步核对发现，已发布 CMeta 0.1.6 的 manifest
  和安装包要求 Base 0.1.6 EXACT。CHttp/Utils 的生产者使用的是同一 CMeta 源码
  基于 Base 0.1.8 构建的 source SDK，不等于该已发布二进制组合。
  已增加 CMeta manifest 约束检查，再次通过正式恢复入口验证会失败于：
  `CMeta 0.1.6 release requires SaltsBase 0.1.6; selected 0.1.8`。
  完整恢复结果不再被导出。日志为同目录 `restore-compatibility.log`。
  最新 CMeta 发布仍为 0.1.6；遵守只使用已发布 SDK 的授权，不构建其源码、
  不修改 EXACT、不换回旧 Base，也不伪造包/target。需要匹配 Base 0.1.8 的
  正式 CMeta 二进制发布后才能继续。
- **配置阻塞（HIGH，独立于依赖）**：实际执行
  `./cmake/WithVs.cmd cmake --fresh --preset msvc-release-user` 时，
  CMake 在读取当前 presets 时先失败：`Invalid "configurePreset": "ci-linux-sanitizer-user"`。
  `cmake --list-presets` 同样失败。原始配置日志为同目录 `configure-msvc.log`。
  用户要求冻结 presets，因此未改无效引用，也未绕过 presets 创建验证工程。
- **旧阻塞已过期**：Utils 0.1.4 不再无条件查找无关的 QuickJS/Lua targets；
  CHttp 0.1.0 不再要求旧聚合 Salts。Toad 未新增、使用或链接 QuickJS。
- **验证结果与范围**：Python/PowerShell 语法、变更范围的空白检查通过，
  `python cmake/ci/test_github_packages.py` 的 6 项现有脚本测试通过。
  这些测试不证明新 SDK 的 C/C++ ABI 或运行时行为；build、CTest、install、
  package 均未运行。当前 CI 另含历史 NuGet 恢复调用及旧 ci-* preset 引用，
  本轮没有将这些旧 CI jobs 改写为新的发布流程。源码与证据临时文件仅在忽略的
  `build/chttp-0.1.0-migration/` 和原有依赖目录。


## 2026-11-13：明确禁止引入 QuickJS

- **用户约束**：本仓库不使用 QuickJS，不为通过配置而添加 qjs、QuickJS
  或 Lua 适配器依赖。Toad 的执行实现仍为自身 Engine 与 MIR。
- **事实与归属**：根 manifest 没有 qjs，生产源码及 CMake 没有 QuickJS API
  或 `Salts::QuickJS` 链接；现有 `Salts::DataBind`、`Salts::Mustache` 等
  目标需要 SaltsUtils，因此不能直接删掉其必需查找。
  已安装的 SaltsUtils 0.1.2 包配置无条件执行
  `find_dependency(qjs CONFIG REQUIRED)` 和 `find_dependency(unofficial-lua CONFIG REQUIRED)`，
  即使下游未使用该包导出的 QuickJS/Lua targets。
- **发布核对**：读取 GitHub 发布 API 及 `v0.1.3` 的
  `cmake/SaltsUtilsConfig.cmake.in`，最新发布仍无条件查找两个后端；
  仅升级该版本无法解决此问题，且它要求另一组匹配的 Base/CMeta SDK。
  一手依据：https://github.com/qigao/salts-utils/blob/v0.1.3/cmake/SaltsUtilsConfig.cmake.in
- **处理**：修正 README 和包文档中将此描述为 Toad 必需依赖的歧义，
  明确记录为上游包依赖边界阻塞。不编辑发布 SDK、不直接 include 其 targets、
  不伪造 qjs 包或 target、不删除必需的 DataBind 依赖，不改 presets/manifest/环境。
- **验证限制（HIGH）**：等待能按实际使用能力查找依赖的正式 SaltsUtils SDK；
  本轮仅修正文档，未重复此前失败的 configure/build/CTest。


## 2026-11-13：补齐 Toad 运行时身份更名

- **触发与选择**：用户指出旧名称仍存在。本轮将先前刻意保留的运行时
  CMeta/插件身份一并更名，取代下方历史记录中的“保留旧协议身份”决定。
- **改动**：引擎 identity、stable_id 和 shape 使用 `toad.engine.*`；
  动态值 shape 使用 `toad.dynamic.*`；类命名域及 hash salt 使用
  `toad.class.*`。插件模块 export/contract ID 为 `toad.module`，错误空间
  为 `toad.plugin`，策略 Function contract 为 `toad.fin.strategy.kelly`。
  同步既有 CMeta 回归断言、头文件说明、README、包及迁移文档。
- **兼容影响（HIGH）**：旧身份的插件及描述符不兼容，类的派生身份也改变；
  宿主与插件必须统一重编译，不新增旧身份别名或并行接口。
  字段布局、枚举值、所有权和脚本语言函数未改。
- **检查结果**：对 `engine/`、`script/`、`modules/` 不区分大小写检索
  两个旧名称均为零匹配。8 个源码/头文件/测试文件相对本轮备份的空白检查
  通过，更新文档的 `git diff --check` 通过；39 个冻结文件 hash 未变。
  当前实际文件名也无旧名称；Git 状态中此前待删除的旧路径未被恢复。
- **剩余范围**：真实 GitHub URL、迁移历史、冻结的公共构建文件和未调用的
  旧独立 CI 验证工程仍含历史名称。本轮不改冻结配置，也不重新启用旧工程。
- **验证限制**：上一轮正式配置已在 SaltsUtils 缺少 `qjsConfig.cmake` 时失败，
  证据为 `build/configure-toad-msvc.log`；配置输入未改，本轮未重复配置，
  未执行 build/CTest/install/package，不能宣称运行时身份迁移已通过测试。


## 2026-11-13：项目更名为 Toad

- **授权与范围**：用户选择 Toad 并要求继续，统一产品、公开 C API、头文件、
  CMake 包/targets、CLI、NuGet 元数据、现有测试和文档。迁移与回滚说明见
  `docs/architecture/engine-layering.md`。未改实际工作区目录或 GitHub 仓库地址，
  未发布包、提交或推送。
- **新入口**：`<toad/engine.h>` / `toad_*` / `Toad::Engine`，
  `<toad/script.h>` / `toad_script_*` / `Toad::Script`；语法 target 为
  `Toad::Syntax`，CLI 为 `toad`，包配置为 `ToadConfig.cmake`，
  NuGet 元数据为 `Toad.Native`。需要宿主与插件统一更新并重编译。
- **兼容边界**：已有结构布局、枚举值、所有权及错误语义不改；稳定
  `turboscript.*` CMeta/插件身份、脚本函数、`.tbs` 扩展名、原生插件的
  逻辑输出名和既有可选 `tbs_` 文件名前缀保留。没有新增兼容别名或版本接口。
- **配置冻结**：39 个受保护文件的 SHA-256 与本轮操作前一致，包含所有
  presets JSON、CMakeOptions、公共 CMake 模块和依赖恢复入口。
  `vcpkg.json` 仅包名改为 `toad`，依赖及其他字段不变；未改 `.env` 或
  CI variables，未新增构建选项。备份与路径映射仅位于忽略的 `build/toad-rename/`。
- **静态验证**：`cmake --list-presets`、`actionlint .github/workflows/native-sdk-release.yml`
  通过；NuGet XML 和导出检查器的 Python 语法有效，公开头文件的 60 个声明与
  export allowlist 一致（尚非二进制导出/ABI 验证）。相对本轮改名前备份的
  254 个文件通过 `git diff --no-index --check` 空白检查；交接与更新文档的
  `git diff --check` 通过。CodeGraph 最终同步成功。
- **正式配置（HIGH，仍阻塞）**：加载现有环境后执行
  `./cmake/WithVs.cmd cmake --fresh --preset msvc-release-user`，失败于
  SaltsUtils 0.1.2 的 `find_dependency(qjs CONFIG REQUIRED)`，缺失
  `qjsConfig.cmake`。原始日志为 `build/configure-toad-msvc.log`。
  未继续 build、CTest、install 或打包。下方已记录的 CHttp 发布包与
  生成器、模块合并/删除问题仍需解决；其中旧 `_tbs` target 引用已随命名
  改成 `toad_*_plugin`，缺失实现或 target 本身未被恢复或跳过。


## 2026-11-13：Engine/Script 命名迁移与配置冻结

- **授权范围**：接续用户的 `exprtk/` → `engine/`、`turbo_script/` → `script/`
  目录调整，去掉内部文件的重复前缀；公开头改用 `<turboscript/...>`，
  引擎符号改用 `tbs_*`/`TBS_*`，对应公开 CMake targets 为
  `TurboScript::Engine`、`TurboScript::Syntax`。
  `turbo_script_*` 宿主函数、共享库/CLI 名称和插件契约保留。
- **用户最新约束**：当前 presets JSON、CMakeOptions、公共 CMake 模块和依赖配置冻结，
  不增加配置变量或选项。参考 `C:/projects/cpp/turbonet/http-services/CMakeLists.txt`
  的现有依赖边界；本次只同步 CMakeLists 中必要的目录、源文件和目标引用。
  操作前后校验 39 个受保护配置文件的 SHA-256，全部保持一致。
  未修改 `.env`、CI variables 或其他工程。
- **实现**：公开头归 `engine/include/engine/` 与
  `script/include/turboscript/`；生成 token header 归 build tree 的
  `turboscript/detail/grammar_gen.h`，安装布局一致。
  内部 include 按目标文件重算相对路径，避免多个 `internal.h` 被错误解析。
  Universe 原生实现与脚本适配分别为 `universe.c` 和 `universe_bindings.c/.h`，
  防止直接去前缀造成覆盖或局部头文件遮蔽。
- **兼容性**：本次是原生源码/include/target 名称变更，所有宿主和插件需更新后重编译。
  结构布局、枚举数值、所有权与错误语义未改；已有 CMeta identity 与 stable_id
  字符串（含历史 `turboscript.exprtk.*`）按协议身份保留，不能为了删去旧名称而更改。
  正式 CMeta 回归用例仍断言这些稳定身份。迁移表、取舍与回滚见
  `docs/architecture/engine-layering.md`。未添加兼容别名或版本分发层。
- **实际验证**：`cmake --list-presets`、`actionlint`、本次改动范围的
  `git diff --check` 通过；受保护配置 hash 比对通过。
  对现有 `msvc-release-user` 执行配置，原始日志保留在
  `build/configure-naming-msvc.log`，退出码为 1。
- **当前第一阻塞（HIGH）**：所选 SaltsUtils 0.1.2 的安装配置执行
  `find_dependency(qjs CONFIG REQUIRED)`，当前 manifest 安装结果不含
  `qjsConfig.cmake`。配置停在根 CMakeLists 的 SaltsUtils 查找，尚未到达
  CHttp、源码目录、生成器、编译、链接或正式 CTest。
  未补 manifest 依赖、切换 SDK、跳过模块或建立独立验证工程。
  先修复当前依赖事实源，再使用现有 preset 完成正式验证。
- **已有合并状态的后续问题（HIGH，静态事实）**：
  `cmake/FindTools.cmake` 仍要求已删除的 in-tree Lemon target/template；
  根安装列表和 Script 测试/CLI 仍引用已移除目录对应的
  `ta_tbs`、`ts_tbs`、`mapper_tbs`、`crypto_tbs` 等 target；
  `fin/src` 中有测试 TU，仍被生产源码 glob 收集；timeseries 源码仍引用缺失的
  `ts_internal.h`，fuzzy 仍引用当前源树/所选 SDK 中缺失的 automaton 头。
  它们来自本次命名前的模块合并/删除，未通过恢复用户删除的目录或静默跳过测试处理。
- **检查限制（MED）**：命名重写和静态检查不能证明行为兼容；全部运行时测试与
  安装/打包仍未执行。全工作区 `git diff --check` 另有未改动文件中的既有空白问题：
  `vcpkg.json`、`vcpkg-configuration.json` 和 `modules/CMakeLists.txt`；冻结文件未为
  清理这些空白而改写。临时备份和命名映射仅在忽略的 `build/naming-migration/`。

## 2026-11-12：已发布 CHttp 阻塞完整构建（HIGH）

- **触发条件**：以最新拆分 SDK 执行
  `./cmake/WithVs.cmd cmake --fresh --preset msvc-release-user`。
- **事实**：已恢复并校验 vcpkg-cache 0.1.3、SaltsBase 0.1.5、CMeta 0.1.5、
  SaltsUtils 0.1.2、CNet 0.1.11、TurboDB 0.1.0、re2c 4.6.7、Lemon 1.0.0
  和 CHttp 2.1.0-rc.6。版本与本轮 SDK 根记录在忽略的
  `build/native-sdk-environment.json`；下载摘要和安装回执在
  `build/dependencies/`。本机 `.env` 的相关非密钥字段已同步，既有凭据保留。
- **事实**：vcpkg manifest 安装完成，MSVC 19.44 编译器探测及
  SaltsBase/CMeta/SaltsUtils/SaltsCore 必需查找成功。随后
  `CMakeLists.txt` 的 CHttp 必需查找失败：
  `SALTS_ROOT must name the installed Salts SDK`。
  详细日志：`build/configure-msvc-release-user.log`。
- **原因**：[CHttp 2.1.0-rc.6](https://github.com/qigao/chttp/releases/tag/v2.1.0-rc.6)
  的已安装 `ChttpConfig.cmake` 仍读取 `SALTS_ROOT` 并执行
  `find_dependency(Salts)`，要求旧聚合 SDK。稳定版 2.0.0 也早于拆分。
  新 CNet 不能作为旧 `Salts` 包的别名，混用会越过反射、插件及原生系统 ABI 边界。
- **授权与处理**：用户明确选择“只使用已发布版本，记录 CHttp 阻塞”。
  未构建 CHttp 当前源码，未修改其发布包，未恢复旧聚合 SDK，也未跳过 net 模块。
  保留配置阶段的原始失败；不继续执行依赖失败配置的 build/CTest/install。
- **继续条件**：发布与 Base 0.1.5、CMeta 0.1.5、Utils 0.1.2、CNet 0.1.11
  相容的 CHttp SDK 后，更新 `.env` 与同名 CI variable `CHTTP_VERSION`，
  重新执行 `restore-native-sdks.ps1 -Rid windows-x64 -Local`。
  使用返回的新根进行 `cmake --fresh --preset msvc-release-user`，随后依次执行
  同名完整 build、CTest 和 `install-msvc-release-user` preset。
- **已完成检查**：SDK 恢复及匹配回执复用成功；CMake configure/build/test preset
  列表解析成功；JSON/YAML、Python 与 PowerShell 语法检查成功；
  `actionlint .github/workflows/native-sdk-release.yml` 和 `git diff --check` 成功。
  `qigao/TurboScript` 的七个同名 CI 版本变量已写入并读回核对，值与 `.env.example`
  一致；未触发 workflow、提交代码或发布包。
- **未验证范围（MED）**：TurboScript 源码及测试尚未编译、链接或运行；
  CHttp 后续依赖查找、生成器、模块与测试图、安装/打包，以及 Linux/macOS/Android
  的完整构建均未通过实际执行资格验证。CI 静态检查不代表 CI 已运行。
  后续可能仍需依据编译错误修正 CMeta/CFlow/DataBind 等集成；不能将本次迁移宣称为完成。

## 迁移时的配置事实源

- 原有工作区已有暂存与未暂存的 preset/依赖改动。本次接续它们，未清空暂存区或提交。
  `AGENTS.md` 等既有用户改动保留；`.codegraph/` 是忽略的本地分析索引。
- 包归属：Base 保留 `Salts::Core`、TinyTest、原生系统 API 与解析器；
  CMeta 使用 `CMeta::CMeta/CFlow/CSTL/Plugin/PluginABI`；Utils 提供 DataBind；
  CNet 的 CMake 包名仍为 `SaltsCore`，根为 `SALTSCORE_ROOT`。
- Base 的线程/文件/进程/时间 API 已去掉旧 `cmeta_*` 前缀；UUID 是 `uuid_t`
  字节数组，表达式构造函数复制 16 字节，不保留调用方指针。头文件及 C++ 宿主、
  插件需一起重编译；脚本函数名保持原有名称。范围与取舍见
  `docs/ARCHITECTURE.md` 的 Split SDK migration 章节。
- 共享 vcpkg release 的 `versions/baseline.json` 不包含 MIR/TRE 的 registry 条目。
  它们来自同一精确 checkout 的 overlay ports；不能仅向 registry packages 列表添加名称。
  `quickjs-ng` 的 port 名不能写成 `quickjs`。Lua/QuickJS-NG 与 JPEG/libyuv 是所选
  上游包导出配置的必需依赖，不是新引入的 TurboScript 执行后端。
- SDK 升级使用不同版本/平台目录；vcpkg 的本轮目录由 manifest 正常完成依赖安装。
  不覆盖其他工程的已安装 SDK，不修改共享基础设施 checkout。
  CI 复用所选基础设施 checkout 的 `setup-vcpkg-curl-cache`，使用其精确工具与缓存策略；
  本地恢复默认使用只读 NuGet feed 和可写本地缓存，保留显式父环境缓存设置。
- 模块无条件组装；正式测试使用 `BUILD_TESTS`，benchmark 使用 `BUILD_BENCHMARK`。
  测试归原模块，benchmark 经 CTest 的 `benchmark` 标签运行。
  CI 使用现有产品 user presets，不再调用独立 installed-consumer/smoke 工程；
  MIR 的源码 marker 自证检查不再注册为运行时测试，原有正式 MIR/Host suites 保留。
  Linux 发布图使用 `llvm-native-benchmark-user`，通过同一轮 CTest 执行正式 suites
  和 benchmark。未提供完整匹配 SDK 的 Windows ARM64、Android x64、macOS GCC
  和 Linux ARM64 GCC 入口不再对外展示。


## 2026-11-15: Toad 0.1.1 Host consumer qualification

- HIGH / fact: RulesForge's real DSO/owner-thread regression against published
  0.1.0 crashed in two simultaneous `toad_registry_init` calls (qsort/strcmp).
  The LLDB backtrace is retained in RulesForge build/toad-debug.log. Each Script
  context had appended builtin modules to a shared reallocating registry.
- Script registration now uses Base sync_once; Engine mutation, sort and lookup
  share a mutex, and copied entries leave its lock. Builtin execution does not
  hold it. No external SDK installation was modified.
- The 0.1.0 bare context/native plugin authorizer did not close ambient builtin
  access. The additive EXPLICIT_CALLS module flag admits named script/registered
  host calls and list construction, rejecting ambient/dynamic invocation before
  lowering. Default flag-zero behavior and the options ABI layout are preserved.
- The user explicitly authorized fixing and publishing Toad, then completing
  RulesForge using only the newly published SDK. Version metadata is 0.1.1;
  released Base/CMeta/Utils/CNet/CHttp/cache versions remain unchanged.
- Local native-release-user configure/full build/CTest passed 61/61, including
  eight concurrent owners and both interpreter/JIT policy execution. No sanitizer
  or non-Windows qualification is claimed by that result. CI/release qualification
  must complete before the RulesForge restore selects 0.1.1.


### Published 0.1.2 and consumer handoff

- The v0.1.1 tag build qualified all four platforms and packed successfully, but
  publication failed because docs/releases/0.1.1.md was absent. NuGet had already
  accepted that version. Its single partial version (ID 1564314974) was removed;
  the v0.1.1 source tag and published 0.1.0 were preserved. No old release was
  rewritten or historical package deleted in this follow-up.
- v0.1.2 includes release notes and version metadata. Source/tag commit is
  a1c99501b92627ec5671ea30416d42145a9edce7. Producer 43620027243 succeeded in
  metadata, Windows/Linux/macOS/Android qualification, pack and publish.
  Release: https://github.com/qigao/TurboScript/releases/tag/v0.1.2
  NuGet Toad.Native 0.1.2 has ID 1564339799.
- Downloaded all six assets and verified GitHub size/digest plus SHA256SUMS, all
  four original manifests (version/source/producer/dependencies), and every
  regular SDK file against the NuGet SDK payload. Audit: build/release-0.1.2/.
- RulesForge restored the original 0.1.2 SDK through its qualified release
  transport, with shared cache/Base/CMeta/Utils roots unchanged. Its full local
  LLVM-MinGW Release suite is 43/43; the real Program regression (including
  owner concurrency and generation publication) also passed 20 repeated runs.
  No unqualified local Toad SDK was substituted for this consumer verification.

## 2026-11-15: CMeta native module authoring and explicit Host attachment

- Existing DSO discovery already used CMeta::Plugin, but the legacy module macro
  duplicated manifest/query publication and closed Host modules could only call
  manually registered Host callbacks. Module publication now delegates to
  CMETA_PLUGIN_DECLARE. TOAD_PLUGIN_FUNCTION/FUNCTION0 reuse CMeta exact invoke
  and value-result declarations; old interface layouts and imports remain intact.
- The exported header-only Toad::PluginABI target supplies producer headers and
  CMeta::PluginABI without an Engine/Script runtime dependency. The new
  toad_script_context_register_plugin explicitly attaches a STARTED passive
  Function plugin from a caller-owned address-stable registry. It validates all
  signatures/collisions/capacity and rolls back failed registration; it performs
  no alternate loading or implicit start. Existing dependency versions, presets
  and feature options are unchanged.
- HIGH / fact: initial typed Host regressions exposed Engine callback and MIR
  numeric-slot conversion of INT64 to double before CMeta admission. Attached
  plugin rows now use the existing PRESERVE_VALUE_TYPES contract and value call
  bridge. Integer/bool tags and native int/long bounds are checked before invoke;
  floating arguments reject lossy large-integer promotion and non-finite values.
  Ordinary Host callbacks retain their prior conversion behavior. HOST_ERROR
  faults the instance under the existing contract; recreate it after destruction.
- Each attachment owns a lease until final context cleanup, including retained
  module/instance/result references after early context close. Callback borrows
  end before lease release. Unregistering a callback does not detach its provider.
  The caller must keep the registry alive and stationary through that interval.
  Native code remains trusted; scalar attachment does not prove purity/isolation.
- examples/native_modules contains independent C11/C++17 producers and a Host
  composing them in both interpreter/JIT, checking cost=132. The Script-owned
  test_script_host_plugin suite has 11 cases covering composition, scalar tags,
  nested helpers, void side effects, conversion failures, collisions, capacity,
  unsupported result/interface manifests, owner/state gates and lease retention.
- Validation: cmake --preset native-release-user; cmake --build --preset
  native-release-user; ctest --preset native-release-user --output-on-failure:
  63/63 passed with released CMeta 0.1.7/Base 0.1.8 on LLVM-MinGW x64 Release.
  cmake --build --preset install-native-release-user also passed. No sanitizer
  or other-platform result is claimed; no independent consumer project was added.
  The additive API is local source newer than released 0.1.2. No release was
  published and RulesForge's released SDK selection was not changed by this task.

## 2026-11-15: Script extension migration to .toad

- Renamed all 21 repository scripts to .toad, including the CLI failure fixture.
  Updated imports, CTest paths, playbook annotations and current documentation.
  Earlier release notes and historical entries describe their original releases.
- The import classifier previously hardcoded a four-byte suffix. It now derives
  the suffix length from the .toad literal, covering both import/import_module.
  This intentionally replaces .tbs admission: consumers must rename scripts and
  update their import paths together. Native plugin names are unaffected.
- The formal quant/IO suites cover nested relative imports, cached exports and
  isolated modules using .toad. Negative cases reject .tbs, .ts, .toad.bak and
  uppercase .TOAD without executing their contents through either import API.
- native-release-user configure/full build and CTest passed 63/63; the install
  preset passed on LLVM-MinGW x64 Release. Presets/options and released SDKs were
  not changed. Ignored editor/session history was not rewritten.
