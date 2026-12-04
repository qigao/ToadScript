# Engine 与 Script 分层及命名

## 职责与依赖

`engine/` 拥有语法、AST、解释执行、动态值、环境、类与内建函数。
`script/` 拥有脚本生命周期、宿主 API、插件加载策略、任务/计时器和 MIR/JIT。
保留这两个 owner，避免让通用解释器依赖宿主调度及 MIR 生命周期。

- `toad_syntax` 静态库包含 re2c lexer、递归下降与 Pratt parser、AST，
  以及 `toad_parse*`、`toad_free`。公开依赖 Base 的日期类型及 Utils 的绑定描述。
- `toad_engine` 静态库包含值、环境、解释执行、类、集合和内建模块。
  公开依赖 Syntax，容器实现使用 CMeta 的 CSTL。
- `toad_script` 共享库包含宿主入口与 MIR/JIT。
  它依赖 Engine，插件加载实现保留在独立私有 loader 组件。

Syntax 不依赖 Engine 的执行实现；Engine 不依赖 Script 或 MIR。
目录、目标和文件名称表达 owner，不建立第二份运行时或语法事实源。

## 2026-11-13 命名迁移

旧 `exprtk/` 和 `turbo_script/` 目录分别改为 `engine/` 与 `script/`。
内部文件依赖所在目录提供上下文：`engine/src/eval.c`、`engine/src/value.c`、
`script/src/host/instance.c`、`script/src/mir/api.c`，不重复完整模块前缀。
Universe 的脚本适配为 `modules/fin/src/universe_bindings.c`，与原生
`universe.c` 区分，避免直接去前缀后发生文件覆盖。

公开头文件统一从 include 根的 `toad/` 命名空间访问：

| 旧入口 | 新入口 |
| --- | --- |
| `exprtk.h` | `<toad/engine.h>` |
| `exprtk_types.h` | `<toad/types.h>` |
| `exprtk_module.h` | `<toad/module.h>` |
| `exprtk_class.h` | `<toad/class.h>` |
| `exprtk_grammar.h` | `<toad/grammar.h>` |
| `simd_helpers.h` | `<toad/simd.h>` |
| `ts_plugin.h` | `<toad/plugin.h>` |
| `turbo_script.h` | `<toad/script.h>` |
| `turbo_script_export.h` | `<toad/export.h>` |
| `ts_plugin_loader.h` | `<toad/plugin_loader.h>` |

引擎 C 标识符从 `exprtk_*`（中间态为 `tbs_*`）改为 `toad_*`、`TOAD_*`；
解析器生成入口为 `toadParse*`。按完整更名要求，CMeta identity、`stable_id`、
shape 和类身份 hash 的命名域统一为 `toad.engine.*`、`toad.dynamic.*`、
`toad.class.*`；插件模块契约为 `toad.module`，插件错误空间为 `toad.plugin`，
策略 Function 契约为 `toad.fin.strategy.kelly`。旧身份不提供兼容别名；
类的派生身份也会改变，跨宿主/插件边界必须使用同一轮重编译产物。
这取代上一轮保留旧身份字符串的选择。已有字段布局、枚举数值、所有权、调用约定和错误语义保持，
没有添加版本分发、兼容别名或重试。宿主 API 从 `turbo_script_*` 改为
`toad_script_*`，简写 `ts_bind_*`/`ts_get_*` 也归入 `toad_script_*`。
CLI 从 `turbo_script_repl` 改为 `toad`，共享库名为 `toad_script`。
脚本扩展名进一步统一为 `.toad`，现有脚本文件及其导入路径需要同步迁移。
脚本函数名和既有可选 `tbs_` 插件文件名前缀保持，原生插件主输出仍为 `net`、`fin` 等逻辑名称。

这是原生源码及包入口的兼容性变更。宿主和插件必须更新 include、引擎符号和
构建 target 后一起重编译。Slate SDK 提供 `toad_engine`、`toad_syntax`、
`toad_script` 和 `toad_plugin_abi`。候选方案是仅改显示名并保留旧原生符号。
采用统一原生命名便于宿主识别归属，代价是需要重编译，不提供旧名字兼容层。
实际 GitHub URL 保持，未执行远端仓库改名或发布。回滚应恢复完整的前一轮
源码、头文件和构建引用，不能只替换某个旧头或已编译插件。

## 生成与验证

Slate 从 `engine/parser/lexer.re` 生成 lexer。语句、声明和类型位置由
`engine/src/grammar/recursive_parser.c` 处理，表达式通过 Pratt 的绑定优先级解析。
旧版 Lemon 的 token 编号保存在源码头文件 `toad/detail/grammar_gen.h`，
继续通过 `<toad/grammar.h>` 提供给 SDK 使用者。
`engine/parser/regenerate.bat release` 通过 Slate 的 `toad_syntax` 目标运行。

此次切换将上下文关键字、模板插值和错误位置归入同一个前端。继续扩展 Lemon
的初期改动较小。手写前端需要显式维护优先级和递归深度，但可以在插值中使用
普通表达式解析并保留原文件位置。`toad_parse*` 沿用原有入口和 arena 所有权。
解析期间借用输入源码。模板片段和插值子树都复制或分配到 AST 的 arena，
随该 arena 一起释放。复制 AST 时将两者复制到目标 arena。递归解析最多进入
512 层，超限和语法错误经现有错误输出返回。宿主模块的 AST 节点和导入配额
覆盖插值子树，模板原始文本计入字符串配额。迁移使用 Engine 语法回归和
Script 的 MIR/JIT 用例验收。
需要回滚时一并撤回 parser、模板 AST 消费和 Slate 构建变更。

测试保留在 owner 的 `test/` 目录，名称使用 `test_engine_*` 与
`test_script_*`。使用当前 `msvc-release-user` 等 user presets 进行 configure、
完整 Slate 构建和正式测试。依赖配置失败时先修复失败的配置。
命名重写及静态检查不能代替编译、链接、生成器执行和正式运行时测试。

## Slate SDK 安装

完整 Release 安装由 `toad` 目标收集公开头文件和 SDK 清单。
Script 和 Engine 库由它的公开依赖关系纳入开发组件安装。Toad 分别恢复
SaltsBase、CMeta 和 SaltsUtils SDK。安装的 `share/Toad/module.json` 复用构建图
里的依赖声明，使下游可以用匹配的 SDK 路径完成链接。

旧版 SDK 的使用者随对应发布版本回滚，并用该版本的依赖重建宿主和插件。
当前使用方式见 [Slate SDK 导入说明](../../README.md#consume-an-installed-sdk-with-slate)。
