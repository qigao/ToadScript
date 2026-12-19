# 调度型 Task

`toad_script_init()` 创建的普通上下文拥有一个单工作线程的协程执行器。
`async` 函数、Promise、`task.spawn` 和定时器共享该执行器。各任务有独立的调用环境。
等待时会释放上下文执行锁，恢复后再取得。宿主不需要提供事件循环。
隔离 Worker 的子上下文不启用这套调度器。

## async、await 和 Promise

```javascript
async function read(n: number): Promise<number> {
    task.yield();
    return n;
}
let left = read(20);
let pair = await Promise.all([left, Promise.resolve(21).then(n => n + 1)]);
let answer = pair[0] + pair[1];
```

调用 `async` 函数得到 `AsyncHandle`。顶层 `await` 等待执行器完成，任务内的
`await` 在需要时挂起当前协程。成功时把独立的结果移交给调用者。脚本抛出的值
会在等待方重新抛出。等待普通值会直接得到该值。

| 操作 | 完成条件和结果 |
| --- | --- |
| `new Promise<T>(executor)` | 立即调用执行器，首次完成、拒绝或未捕获的异常决定结果 |
| `Promise.resolve(value)`、`Promise.reject(reason)` | 成功值或拒绝原因。`resolve` 收到已有句柄时保留同一个任务身份 |
| `all(inputs)` | 全部成功时按输入顺序返回列表，任一拒绝时提前失败 |
| `allSettled(inputs)` | 等待全部完成，逐项给出 `{status, value}` 或 `{status, reason}` |
| `any(inputs)` | 首个成功值。全部失败时抛出包含有序 `errors` 的对象 |
| `race(inputs)` | 首个完成值或错误。空输入立即报错 |
| `then(ok, failed)`、`catch(failed)` | 选择对应回调。返回的异步句柄会继续等待，未处理的结果或错误继续传递 |
| `finally(cleanup)` | 清理回调不接收参数。清理成功保留原结果，失败则传播清理错误 |

聚合接受向量、类型化数组、列表或集合。`Promise.all<number>(set(40, 2))`
会检查每个元素。集合的迭代顺序由集合决定。`all([])` 和 `allSettled([])` 返回空列表，
`any([])` 拒绝并携带空的 `errors`。同一个句柄在一次聚合中可占多个位置。

**一个句柄只能消费一次。** `await`、聚合或链式操作会取得结果的消费权。
复制句柄不会复制任务。聚合准入失败会撤销本次已取得的消费权。聚合提前完成时，
其余任务继续执行，结束后由执行器释放。需要阻止后续副作用时，可主动请求取消。
丢弃一个从未等待的独立句柄前，应对已结束的任务调用 `task.release(handle)`。

## 回调类型与所有权

`then<Ok, Recovery>` 分别检查成功值和恢复值。可以省略第二个类型，也可以使用
`catch<Recovery>`。输入没有失败时，`catch` 直接传递成功值。省略成功回调或传入
`null` 时，`then<Ok>` 仍检查原值。回调返回句柄时先等待完成，再执行检查。
类型不匹配会拒绝链上的新任务。下游的成功回调不会收到不符合约束的值。

提交链式操作时，任务只在准入过程中借用调用位置和具体类型实参。它把需要保留的
信息复制到消费任务自己的内存池，之后才取得源句柄的消费权。复制失败或超出
`max_task_bytes` 会让这次提交失败，调用方仍可以等待源句柄。准入成功后，释放
原编译计划不影响后续回调。任务结束并回收后，这些类型随任务一起释放。

## 构造 Promise

[构造示例](../zh/language-guide.md#promise-构造与等待)展示了定时器如何完成异步结果。
调用前先预留一个任务槽。容量不足时不调用执行器。执行器可以省略不需要的回调，
也可以把它们保存到外层变量。`resolve()` 和 `reject()` 传递 `null`，
有具体返回类型的 `resolve` 需提供符合约束的值。`resolve(other)` 接管异步句柄
`other` 的消费权。自引用、循环等待或接管已用句柄都会拒绝当前 Promise。

未完成的 Promise 会一直保留任务槽，`await` 将等待到它完成或被取消。
只在还有任务、定时器或宿主操作能完成它时等待。调用 `task.cancel(p)` 后，
用 `try { await p; } catch (e) { ... }` 消费取消结果，或用 `task.release(p)`
释放已经结束的任务。重复回调与在槽位复用后到达的旧回调不改变结果。
取消外层 Promise 不会撤销已提交的定时器、执行器和被接管任务的副作用。

如果执行器是 `async` 函数，函数体额外占一个任务槽。调度器回收私有句柄，
并把执行器在首次完成前抛出的错误传给外层 Promise。普通返回值被忽略。
生成器调用只创建一个迭代器，因此不能作为执行器。异步执行器的错误传播及
每个句柄只消费一次是 Toad 的调度约定。

## 异步生成器的任务槽

`async function*` 绑定参数后返回迭代器，首次 `next()` 才执行函数体。
每个 `next`、`throw` 或 `return` 请求都占用一个现有的任务槽。
同一实例按请求顺序推进。请求排队时取消其中一项会移除该项，
其余请求继续等待前序项完成。取消正在执行的任务仍遵循协作取消规则。

`for await...of` 通常一次只提交一个请求。如果函数体再提交 `Promise.resolve`、
普通异步任务或委托迭代，必须为这些任务预留容量。并发提交多次 `next`
再用 `Promise.all` 收集时，聚合本身还需要一个槽。未消费的已完成结果也占用槽。
生成器直接或通过另一个等待中的生成器再次请求自身时会报错。
[语言示例](../language-guide.md#async-generators)展示了提前退出时的关闭行为。

## 脚本 API

| API | 返回值 | 错误条件 |
| --- | --- | --- |
| `task.spawn(callback)` | 正整数 task ID | 回调无效、上下文正在关闭或容量耗尽 |
| `task.yield()` | `0` | 只能在托管任务内调用 |
| `task.sleep(delay_ms)` | `0` | 只能在 task 内调用；delay 必须是 `0..4294967294` 的整数 |
| `task.join(task_id)` | 目标 task 的结果 | 只能在 task 内调用；不能 join 自身；目标失败时当前 task 也失败 |
| `task.status(task_id)` | 状态字符串 | ID 类型非法时终止当前执行；未知或已 release 的 ID 返回 `"invalid"` |
| `task.result(task_id)` | 已完成 task 的结果 | 目标尚未完成、失败、取消或 ID 无效 |
| `task.cancel(idOrHandle)` | 请求是否被接受 | 未知或已终止的任务返回 `false` |
| `task.release(idOrHandle)` | 是否已释放 | 活动中、仍有读者、等待者或异步消费者的任务不能释放 |
| `task.active_count()` | 活动 task 数 | 不接受参数 |

`task.status(id)` 返回 `scheduled`、`running`、`waiting`、`cancelling`、
`completed`、`failed` 或 `cancelled` 等状态。`join` 将等待者登记到目标任务，
目标进入终态时唤醒等待者。每个等待者在取消或恢复时解除登记。

## 并行 HTTP 示例

```javascript
import("net");

var first = task.spawn(() => {
    return http.get("https://example.com/", map { timeout: 5000, transport: "auto" });
});

var second = task.spawn(() => {
    return http.get("https://www.iana.org/", map { timeout: 5000, transport: "auto" });
});

var report = task.spawn(() => {
    var first_response = task.join(first);
    var second_response = task.join(second);
    print(first_response);
    print(second_response);
    task.release(first);
    task.release(second);
    return 0;
});
```

仓库内版本见 [task_parallel_http.toad](../../examples/task_parallel_http.toad)。`http.get()` 对当前脚本 task 仍是同步调用：函数返回后下一行才执行；底层连接、发送和接收等待会挂起当前 coroutine，因此其他 task 可以继续运行。这是协作式并发，不是多线程并行，CPU 密集代码必须显式 `task.yield()` 才会让出执行权。

`http.get()` 与 `http.post()` 通过 `CHttp::Client` facade 发起请求。options 中的 `transport` 可取 `"auto"`、`"h1"` 或 `"h2"`；默认 `"auto"` 会先尝试 HTTP/2，只在连接阶段、尚未发送请求数据时回退到 HTTP/1。显式 `"h2"` 不执行 H1 fallback。`ws.*` 继续使用 CoroNet 的 `ws://` / `wss://` 客户端，因为当前 Salts facade 未公开 WebSocket 客户端句柄；现有 task 连接隔离和取消语义不变。

## 结果、容量与错误

- registry 是 task 状态的唯一事实源，拥有 ID、状态、独立 caller env、结果、错误摘要和 wait-list。
- 默认容量是 64，宿主可在没有活动 task 时调用 `toad_script_set_task_capacity()` 调整，合法范围是 `1..65536`。
- `task.spawn` 的结果和失败记录一直保留到 `task.release(id)`、重新配置空闲注册表或关闭上下文。
  先消费结果，再释放记录。`toad_script_set_task_capacity` 会丢弃旧的终态记录。
- Promise 聚合和回调链也占用任务槽。输入快照和结果受
  [单任务内存配额](memory-policy.md)约束。注册表、执行器队列和协程池各有容量限制。
- 每个 task 使用独立 Engine caller env，所以 `flow`、错误、递归/循环计数和返回值不会与其他 task 共享；闭包捕获值及根环境中的 native/module 函数仍按既有语言规则解析。
- 未捕获异常只把当前 task 标记为 `failed`，不会污染根脚本环境。CLI 在 event loop 排空后发现保留的 failed task 会返回非零退出码。

## 取消与关闭协议

取消是协作式的。`task.cancel` 提交请求后，休眠或等待中的任务可以被唤醒。
正在执行的原生调用可能继续到下一个可中断点。宿主关闭时，`toad_script_free`
阻止新增工作并请求取消。不要从已经释放的上下文读取状态。

## 宿主集成

```c
int run_batch(void) {
    toad_script_ctx_t *ctx = toad_script_init(TOAD_SCRIPT_INIT_DEFAULT);
    if (!ctx) return -1;
    int rc = toad_script_set_task_capacity(ctx, 64);
    if (rc == 0)
        rc = toad_script_run(ctx, "result = await Promise.resolve(42);");
    if (rc == 0 && toad_script_get_num(ctx, "result") != 42.0) rc = -1;
    toad_script_free(ctx);
    return rc;
}
```

## 架构决策

同一上下文的脚本共享可变环境。把回调分发给多个原生线程会改变所有模块的同步要求。
在执行器上同步阻塞又会阻止被等待的任务运行。这里将结果、等待者和消费状态放在有界
任务注册表内，在同一执行器上通过完成通知恢复协程。每个被聚合的任务只登记一次。
代价是调用者需要规划任务容量和消费顺序。

构造器复用上述注册表。曾经为每个待定结果挂起一个协程，执行器返回后的回调
还要等协程恢复才能发布结果，此时紧接着调用的 `race([p, 7])` 会误选 7。
现在等待回调只保留任务槽，普通值在回调返回前发布，接管仍在运行的任务才提交
等待协程。解析和拒绝回调只保留不可复用的任务编号和分支标记。构造器的结果类型和
链式操作的回调类型都由接收任务持有。这样可以在执行器运行或输入被消费前检查配额，
也避免为每个带类型的构造器额外创建一次函数调用和闭包。任务池要为类型副本留出空间。
容量不足会在准入时报错。
环境执行锁保护值的复制，调度器互斥锁保护状态、消费权及唤醒。关闭和首次完成
竞争时仅有一个路径负责收尾。现有静态方法调用无需迁移。若要回退，需要同时撤回
构造入口、任务内的类型副本、内部回调绑定和待定状态，保留原静态方法和聚合协议。

- timer 保持串行、不重叠语义；需要并发 I/O 的 timer callback 可快速 `task.spawn()` 后返回。
- `ws.*` 在 managed task 内按 task 隔离连接；多个 task 可并行调用同名的
  `ws.connect/send/consume/close`，不会覆盖彼此的 socket。root 环境中的 `ws.*` 仍保持
  原有单连接语义。task WebSocket 注册表最多同时持有 256 条连接，满时连接失败；
  `task.cancel()` 可中断等待中的 WebSocket connect/send/consume。
- `ws.consume(timeout, callback)` 将帧限制在 callback 生命周期内；只有 callback
  明确返回的值才逃逸到 task 环境并计入 task 配额。仓库中的
  [Polymarket long-run 示例](../../examples/polymarket_multi_channel_long_run.toad)
  展示了有界接收、有限重连、同步 Observer 背压与采样输出。
- 现有宿主可以继续使用数字任务 ID。需要顺序组合结果时可以改用 `async` 和 `await`。
  回滚前排空任务并关闭上下文，使用匹配的引擎与 Script 构建重新创建。句柄不能跨上下文迁移。

验证入口为 [Task 测试](../../script/test/test_script_task.c) 和
[异步语法与 Promise 测试](../../script/test/test_script_ast.c)。
