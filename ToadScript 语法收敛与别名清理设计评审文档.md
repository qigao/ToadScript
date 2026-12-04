# **ToadScript 语法设计评审与别名清理方案**

**版本**：v1.2（第一批别名删除落实稿）  
**对标基线**：TypeScript 语法习惯 & `docs/DSL_CHARTER.md`  
**关联源码**：`engine/parser/lexer.re`、`engine/src/grammar/recursive_parser.c`、`engine/src/grammar/parser.c`、`engine/src/validate.c`、`engine/src/eval.c`、`engine/src/class.c`、`script/src/mir/`

# **1\. 评审背景与核心原则**

根据 `docs/DSL_CHARTER.md`，ToadScript 的定位是**面向宿主嵌入、数值向量与量化数据处理的类 TypeScript 脚本引擎**，而非完整 TypeScript 或通用脚本语言的替代品。该章程第 5 节明确列出了"Non-Goals"：

* 不追求"为了看起来现代"而堆砌语法；  
* **拒绝为同一常见操作保留多种相互竞争的写法（multiple competing ways to do the same common task）**；  
* 解释器与 MIR JIT 的语义一致性优先于语法广度。

随着 ToadScript 从早期表达式求值器（`exprtk`）逐步演进为支持 OOP、函数式管道与 MIR JIT 的脚本语言，词法器（`lexer.re`）与前端实现积累了大量历史别名和类 TS 语义偏差。当前构建入口已经使用手写递归下降前端与 Pratt 表达式解析器（`engine/src/grammar/recursive_parser.c`）；旧 `engine/parser/grammar.y` 不再是活动语法事实源。本文从**与 TypeScript 的对比评审**出发，结合仓库内 `examples/`、`engine/test/`、`script/test/` 与文档的引用情况，提出一套可分阶段落地的**语法收敛与别名取消方案**。

# **2\. 与 TypeScript 的语法对比评审**

## **2.1 核心语法维度对照**

| 维度 | TypeScript | ToadScript（当前实现） | 评审结论 |
| :---- | :---- | :---- | :---- |
| **类型系统** | 编译期静态结构化类型，运行时擦除 | 动态类型为主；仅 `class` 字段与方法参数支持 `name: Type` 且保留到运行时（驱动 `mapper` Schema 校验与重载） | 运行时 Schema 价值高，但语法位置不对称 |
| **变量声明与作用域** | `let`/`const` 块级作用域；`var` 函数级；严格模式禁止隐式声明 | `var` 与 `let` 映射到同一 `toad_TOKEN_VAR`；赋值沿环境链更新已有绑定，解释器与验证器的块作用域模型尚未完全一致 | **高风险陷阱**：必须先冻结声明、遮蔽、外层赋值和 `const` 规则，才能收敛别名 |
| **数值模型** | IEEE 754 `number` \+ `bigint`（`1n`） | 词法期区分精确 `int64` 与 `double`，内置 `decimal`/`money`，拒绝前导零数字 | **显著优势**，契合金融/数值场景 |
| **集合与对象字面量** | `[...]` 异构数组；`{}` 统一表示对象 | `[...]` 默认数值 `vector`；同时存在 `map{}`、`{k: v}`，但空 `{}` 永为代码块；`map` 保持上下文关键字，`struct` 已恢复为普通标识符 | 保留 `map{}` 与受控裸 map 字面量；删除 `struct{}` 别名后不再扩大结构字面量语法 |
| **运算符与数据流** | `===`/`!==`、`**`（幂）、`^`（异或）、`?.` \+ `??`；无原生管道与切片 | 仅 `==`/`!=`；`^` 为幂运算；支持 `|>` 与 `v[a..b]`；现已补齐 `?.` 与 `??` | `|>` 与切片是亮点；`^` 语义反转；空值运算符已完成首轮收敛，混用限制仍需后续版本决策 |
| **控制流** | 语句导向；`switch` 默认穿透需 `break`；`else if` | 表达式导向；`switch` 无穿透（匹配即返回）；仅保留 `else if` | 无穿透与表达式化优于 TS，分支拼写已收敛 |
| **OOP 与接口** | `interface` 编译期擦除，不可 `instanceof`；有 `get`/`set` | `interface` 为运行时一等值，支持 `instanceof`、`final` 与类型距离重载；无 `get`/`set` | 更接近精简版 Java/C\# 运行时 OOP |
| **异步与生成器** | `async`/`await` 与 `function*`/`yield` | `async function` 调用返回由 Task 注册表管理的 `AsyncHandle`，`await` 支持 AsyncHandle 和 WorkerHandle | 两种 MIR 模式共享 Task 调度与错误传播契约。生成器仍待设计 |

## **2.2 应坚定保留的领域优势**

* **一等管道 `|>` 与切片 `v[start..end]`**：`|>` 在当前 Pratt/infix 路径中保持显式的管道语义，数据流表达力优于 TS。  
* **运行时 Schema 驱动的 `class`/`interface`**：同一份类定义同时服务于业务逻辑、`instanceof` 校验以及 `mapper`（JSON/YAML/XML）强校验序列化，避免引入外部校验库。  
* **`switch` 无穿透与严格数值词法**：消除了 JS/TS 中遗漏 `break` 和八进制前导零/大整数精度丢失等历史坑。

## **2.3 亟待修正的语法设计问题**

* **声明与赋值语义未分离**：`var`/`let` 在解释器中最终进入环境更新路径，尚未完整区分“当前作用域新建绑定”与“沿作用域链修改外层变量”；`const` 的嵌套遮蔽行为也需要单独冻结。  
* **类型标注位置不对称且 AST 复用不洁**：`name: Type` 仅限 `field_def` 与 `method_param`，普通函数与变量不支持；`method_param` 借用了 `TOAD_NODE_MEMBER_ACCESS` 节点存放类型名，`class.c`、`validate.c` 与 MIR 后端均依赖这一编码。
* **可选链与空值回退的语义仍需持续冻结**：当前已补齐 `?.` 配套的 `??`，并实现 null-only、value-preserving、短路回退；但是否仿照 TypeScript 禁止与 `&&`/`||` 直接混用，仍需在兼容性评估后决定。
* **模板字符串路径不一致**：正常源码已经在解析期拆解模板插值；`eval.c` 仍保留面向手工构造 raw template AST 的二次解析 fallback。需要修复或隔离该 fallback，并明确 `${...}` 是表达式还是语句块。

# **3\. 语法别名全量盘点与取消方案**

以下基于当前仓库（`examples/` 与 `engine/test/`、`script/test/`）的源码扫描统计，按迁移成本与收益将所有语法别名划分为三个处理梯队。

## **3.1 实测引用统计与处置决策表**

| 语法类别 | 当前共存写法 | examples/ 命中数 | test/ 命中数 | 建议唯一规范（Canonical） | 拟取消/清理的别名 | 实施梯队 |
| :---- | :---- | :---- | :---- | :---- | :---- | :---- |
| 空值字面量 | `null` / `nil`（历史） | `null`: 18, `nil`: 0 | `null`: 152, `nil`: 0 | **`null`** | `nil` 已在 lexer 边界直接拒绝，不再映射为空值 | **第一梯队（已完成）** |
| 不等比较符 | `!=` / `<>`（历史） | `<>`: 0 | `<>`: 1 | **`!=`** | `<>` 已不再作为单一 token | **第一梯队（已完成）** |
| 映射/结构字面量 | `map{}` / `struct{}` / `{k: v}`（历史） | `map{`: 10, `struct{`: 0 | `map{`: 86, `struct{`: 2 | **`map{...}`**（及受控 `{k: v}`） | `struct{...}` 已删除，`struct` 恢复为普通标识符 | **第一梯队（已完成）** |
| 条件分支 | `else if` / `elif`（历史） | `elif`: 0 | `elif`: 1 | **`else if`** | `elif` 已在 lexer 边界直接拒绝，不再参与条件解析 | **第一梯队（已完成）** |
| 函数声明 | `func` / `function` / `f(x) = expr`（历史） | `func`: 3, `function`: 14 | `func`: 307, `function`: 153 | **`function`** | `func` 已删除。旧式 `f(x) = expr` 另按实际语义评审 | **关键字收敛已完成** |
| 变量声明 | `var` / `let` / 隐式赋值 | `var`: 90, `let`: 18 | `var`: 492, `let`: 61 | **`let`** \+ **`const`**（见 3.2） | 取消 **`var`**（或与 `let` 明确区分作用域后弃用 `var`） | **第二梯队（弃用过渡）** |
| 逻辑运算符 | `&&`/`||`/`!` 与 `and`/`or`/`not` | `and`: 26, `or`: 8, `not`: 9 | 均有较多覆盖 | **`&&` / `||` / `!`** | 设过渡期后取消 **`and`/`or`/`not`**，释放标识符命名空间 | **第二梯队（弃用过渡）** |
| 映射字面量双轨 | `map{k: v}` vs 裸 `{k: v}` | `map{`: 10 | `map{`: 86 | 明确主推 **`map{...}`** 或完善裸 `{}` | 消除 `{x}` 简写仅在 `map{x}` 可用、空 `{}` 为块的不一致 | **第三梯队（规范收敛）** |

## **3.2 第二梯队关键取舍说明**

* **`let` vs `var`（推荐收敛到 `let` \+ `const`）**：  
  * 虽然仓库历史测试中 `var` 占比更高（492 vs 61），但既然 ToadScript 定位"类 TypeScript 语法"，`let` \+ `const` 是现代 TS 开发的绝对主流。  
  * **关键前提**：收敛到 `let` 时必须同步修正运行时语义——`let x = ...` 必须在**当前词法作用域**创建新绑定，而非直接覆盖外层同名变量；无前缀的 `x = ...` 仅用于更新已存在变量，未找到绑定时应按既定错误契约失败，不能静默创建隐式全局。需要覆盖 `if`、循环、闭包和 `const` 遮蔽测试。
* **函数关键字统一为 `function`**。
  * 命名声明、匿名表达式和异步函数使用同一关键字。旧拼写 `func` 在词法阶段报错并提示迁移。
  * **旧式数学赋值定义不可直接视为箭头函数别名**：当前实现对 `f(x) = x * 2` 生成命名函数定义，对 `let f = x => x * 2` 生成捕获闭包；递归、提升、命名空间和闭包行为不同。取消前必须给出迁移规则和兼容测试，不能仅删除一个语法分支。  
* **`&&`/`||`/`!` vs `and`/`or`/`not`**：  
  * 取消英文逻辑关键字可与 TS 保持一致，同时释放 `and`/`or`/`not` 的标识符命名空间。当前 lexer 已将两套拼写归一为同一 token，且解析上下文没有独立 warning 通道；需要先保留原始 spelling 或使用 deprecated token，再发出带位置的弃用诊断。  
* **移除 `nil`、`<>`、`elif` 与 `struct` 的边界**：  
  * 计数不能只覆盖 `examples/` 与测试；当前文档、生成 token 头、公共消费者和上下文标识符行为也属于迁移面。  
  * 本批次已确认 lexer 不再发出这些旧语法 token，解析器分支同步删除；旧 token 数字仅因 ABI 稳定保留，不能作为重新接受旧拼写的理由。  
  * 公共 token 编号必须保持稳定；删除拼写不等于回收或重排旧编号。

# **4\. 半成品语法与文档偏差清理**

| 问题项 | 当前源码现状 | 收敛方案 |
| :---- | :---- | :---- |
| **语言级 `async`** | 解析器保留异步含义，将函数体降为 Task 回调。调用方绑定参数并提交，executor 执行函数体 | 调用返回一次性 `AsyncHandle`。顶层等待释放环境锁，协程等待挂起，任务异常在等待位置传播。见 [执行模型](docs/architecture/toad-executor-runtime.md#language-level-async) |
| **`function*` / `yield` 协程语法** | 语言级 `yield` 词法未开放，AST/公共协程声明仍有残留；脚本层另有独立的 `task.yield`，二者不是同一语法能力 | 先决定 `yield` 是保留字、普通标识符还是显式不支持；在生成器 resume、生命周期、异常和所有权协议冻结前，不删除公共结构，也不宣称已支持协程 |
| **单引号字符串文档偏差** | `docs/zh/syntax-features-analysis.md` 列出 `'abc'`，但 `lexer.re` 仅支持 `"` 与 `` ` `` | 明确二选一：要么保持"仅双引号 \+ 反引号"并修正中文文档，要么在 `lexer.re` 补齐单引号字符串规则（推荐仅保留 `"` 与 `` ` ``，减少字面量别名） |
| **空值合并 `??`** | 已支持 `a?.b` 与 `a ?? b`；`??` 使用追加的公共 token 85，位于 `||` 与条件表达式之间，左结合并按优先级允许与 `&&`/`||` 混用 | 已在 lexer、Pratt 解析器、解释器和 MIR value-runtime 路径实现 null-only、value-preserving、短路语义；后续仅需根据版本兼容策略决定是否增加 TypeScript 风格的混用诊断 |

# **4.1 必须先冻结的语义契约**

别名删除和新 token 接入都必须以以下契约为前置条件；未冻结时只允许做文档、诊断和测试准备，不直接改变 lexer 接受集合：

* **绑定与作用域**：定义 `let`、`const`、隐式赋值的创建/更新/遮蔽/重复声明/闭包捕获规则，并明确 `if`、循环和函数体是否创建词法作用域。解释器、验证器和 MIR 必须共享同一规则。
* **异步语法**：`async function` 是正式语法。参数绑定沿用普通函数规则，函数体由 Task 执行。`await` 消费异步句柄，普通值按原类型返回。
* **空值合并**：规定 `??` 只判断 `null` 还是同时判断其他空值、结果是否返回原操作数、左结合下右侧是否短路，以及与 `&&`/`||` 的无括号混用是否报错。
* **模板插值**：规定 `${...}` 只接受表达式还是接受语句序列；解析期 AST 是唯一事实源，raw template fallback 仅能服务明确的内部构造路径。
* **类型标注 AST**：从 `TOAD_NODE_MEMBER_ACCESS` 拆出独立字段前，列出 `class.c`、`validate.c`、AST copy/free、解释器和 MIR 的全部消费者，并定义缺失类型、重复类型和运行时 Schema 错误。
* **公共 token ABI 与诊断**：旧 token 数字永久保留；新增 token 只追加编号。弃用诊断必须能报告原始拼写、行列和替换建议，不能依赖已归一化的 token 猜测。

## **4.2 当前批次实施决策**

第一批删除的语法别名为 `nil`、`<>`、`elif` 和 `struct{...}`。单独的 `struct` 仍是普通标识符。公共 token 编号保持稳定。`??` 使用新增编号 `85`，在逻辑或与条件表达式之间左结合求值。左值非 `null` 时直接返回左值，右表达式短路。`??` 可与 `&&`、`||` 按优先级混用。

语言级 `async` 为必需能力。同步函数使用 `function`。异步函数使用 `async function`，读取异步结果时显式 `await`。旧式结果 map 使用 `packet.value` 显式读取。

# **5\. 前端改造落点与分阶段实施路线**

## **5.1 涉及文件与改动范围**

* `engine/parser/lexer.re`：在保留公共 token 编号的前提下，旧语法别名已停止生成；后续仅处理第二梯队别名的明确迁移决策，并维护 `??` 的词法回归覆盖。  
* `engine/include/toad/detail/grammar_gen.h`、`engine/include/toad/grammar.h`：保留已追加的 `toad_TOKEN_NULLISH`，不得重排或回收已有 token；同步维护生成头和 ABI 说明。  
* `engine/src/grammar/recursive_parser.c`、`engine/src/grammar/parser.c`：旧 `elif`/`struct{}` 解析分支已删除，继续维护 `??` Pratt 优先级/结合性、模板插值边界和声明/函数语法决策；不再把 `engine/parser/grammar.y` 作为改造目标。  
* `engine/src/validate.c`、`engine/src/runtime.c`：实现统一的声明/赋值/作用域规则；诊断层增加弃用与不支持语法的结构化信息，不能在 token 已归一后猜测别名。  
* `engine/src/eval.c`、`engine/src/class.c`、AST copy/free 代码与 `script/src/mir/`：保持已落地的 `??` 短路语义，继续落实 `let` 绑定、类型标注 AST 迁移以及解释器/MIR 语义一致性。  
* `docs/`、`examples/`、`engine/test/`、`script/test/`：同步更新语言指南、清理旧写法，并为每个弃用别名、作用域、模板、`??`、`async/await` 和失败路径增加正式回归测试。

## **5.2 分阶段实施计划**

* **阶段零（P0 — 基线与契约）**：  
  * 将递归下降 + Pratt、当前模板 AST 路径、Worker/Task `await` 事实写入规范；冻结绑定/作用域、`async`、`??`、模板插值和 token ABI 契约。  
  * 修复单引号文档偏差；补充弃用诊断接口和原始 spelling 传递，不改变旧源码接受集合。  
* **阶段一（P1 — 语义对齐与别名弃用期）**：  
  * 确认 `let`/`const` 与 `&&`/`||`/`!` 的收敛契约，按决定迁移 `docs/`、`examples/` 和测试集。函数关键字已统一为 `function`。
  * 区分当前作用域声明与外层赋值；扩展 `??` 的边界/诊断回归；清理 `method_param` 的 AST 债务；为旧式 `f(x) = expr` 提供基于实际语义的迁移方案。  
* **阶段二（P2 — 正式移除）**：  
  * `nil`、`<>`、`elif`、`struct{}` 已在本批次停止接受旧语义；后续仅处理已确定的第二梯队别名，保留旧 token 数字但不再生成旧 AST。  
  * 同步更新文档、示例、测试和发布说明，明确源码迁移工具或失败信息。  
* **阶段三（P3 — 能力扩展）**：  
  * 语言级生成器和更广泛的类型标注可以在现有递归下降/Pratt 前端继续设计。  
  * 生成器/协程必须先冻结 resume、生命周期、异常和所有权协议，再开放 `function*`/`yield` 语法。

