# Toad

**Toad 是使用类 TypeScript 语法的嵌入式脚本引擎，原生运行时直接解释 AST。**

可在同一个上下文中执行源码，也可复用宿主持有的编译计划。语言支持类型注解、
泛型接口、枚举、闭包、集合操作、同步和异步生成器以及 Promise 任务。
[声明宿主输入](language-guide.md#声明宿主输入)说明了编译计划如何检查不同上下文的数据。
[测试与基准](../../script/test/README.md)介绍了冷编译、重复执行和长时复用的验证方法。
[执行速查](../jit-quick-reference.md)介绍了各个入口的职责和生命周期。

这门语言实现了一个接近 TypeScript 的子集，用于嵌入式自动化、数据转换、轻量分析和宿主应用扩展。

---

## 🚀 快速链接

### 用户文档
- **[快速开始](getting-started.md)** - 5 分钟教程，编写你的第一个脚本
- **[语言指南](language-guide.md)** - 完整的语法参考和语言特性
- **[语法特性分析](syntax-features-analysis.md)** - 当前语法能力、OOP、AST 与数值 AOT 边界和缺口
- **[API 参考](api-reference.md)** - 内置函数和标准库

### 开发者文档
- **[插件开发](plugin-development.md)** - 使用 C/C++ 扩展 Toad
- **[模块文档](../modules/)** - 领域特定模块指南
- **[架构设计](../advanced/architecture.md)** - 内部设计和实现

### 速查表
- **[数学函数](../api/math_cheatsheet.md)** - 数学函数速查
- **[向量操作](../api/vec_cheatsheet.md)** - 向量/数组操作
- **[技术分析](../api/ta_fin_cheatsheet.md)** - TA 指标和金融函数

---

## ✨ 核心特性

### 现代化语言设计
- **TypeScript/JavaScript-like 语法**，适合嵌入式脚本编写
- **动态类型**，支持类型内省（`typeof`、`is_number` 等）
- **箭头函数**和闭包：`(x) => x * 2`
- **解构赋值**：`let [a, b] = [10, 20]`
- **管道操作符**：`data |> filter(x > 0) |> sum()`
- **可选链**：`user?.address?.city`
- **类和接口**：`class` / `interface` / `extends` / `implements` / `super`

### 丰富的数据类型
- **数字**：64 位浮点数
- **字符串**：UTF-8，支持模板字符串
- **向量**：高效的数值数组
- **对象**：parser API 返回的 plain record，class instance 表达强类型对象
- **映射**：基于哈希表的键值存储
- **列表**：异构集合

### 内置库
- **数学与矩阵**：标量数学、统计、矩阵辅助函数、线性代数
- **字符串**：UTF-8 文本操作、解析、格式化、模板
- **时间序列 / TA / 金融**：rolling/window、技术指标、风险指标、组合辅助函数
- **文件 I/O**：读写文件、目录操作
- **日期/时间**：解析、格式化、时间戳

### 可扩展架构
- **插件系统**：通过 `import("plugin_name")` 动态加载 C/C++ DLL
- **模块化**：清晰的命名空间分离（`ts.*`、`ta.*`、`strategy.*`）
- `toad_script_run` 和 `toad_script_run_jit` 共用 AST 解释器，后者使用有界缓存。
- `toad_script_compile` 产生可复用的计划，`toad_script_exec` 读取当前绑定。
- 浏览器数值子集可直接从 AST 发射 C 函数，再编译为 WebAssembly。

---

## 📦 安装

### 从源码构建

先按[仓库构建说明](../../README.md#build-and-test)恢复匹配的 SDK 并配置 `.env`。

```bash
slate doctor --preset release
slate build --preset release
slate test --preset tests
slate install --preset release --components runtime,dev --prefix build/slate-stage
```

### 使用预编译二进制
从 [ToadScript Releases](https://github.com/qigao/ToadScript/releases) 选择与编译器 ABI 匹配的 SDK。

---

## 🎯 快速示例

```javascript
interface Reading { amount: number }
let rows: Reading[] = [{amount: 19}, {amount: 21}];
let adjusted = rows.map(row => row.amount + 1);
print(adjusted.reduce((total, n) => total + n, 0)); // 42
```

---

## 🌍 语言支持

- **English**: [Primary documentation](../README.md)
- **中文**: 主文档（当前目录）

---

## 📚 模块生态系统

Toad 提供了丰富的可选模块：

| 模块 | 说明 | 文档 |
|--------|-------------|---------------|
| `ta` | 技术分析指标 | [ta_fin_cheatsheet.md](../api/ta_fin_cheatsheet.md) |
| `fin` / `strategy` | 风险指标、策略上下文、组合辅助函数 | [ta_fin_cheatsheet.md](../api/ta_fin_cheatsheet.md) |
| 内置向量 | 向量操作，无需导入 | [vec_cheatsheet.md](../api/vec_cheatsheet.md) |
| `net` | HTTP/WebSocket 网络 | [任务及网络](../advanced/tasks.md) |
| `ts` | 时间序列函数 | [模块源码](../../modules/fin/src/mod_timeseries.c) |

---

## 🛠️ 开发

### 项目结构
```
Toad/
├── engine/          # 核心解析器、解释器、内置模块
├── script/          # 宿主 API、AST 计划、任务和 Worker
├── modules/         # 原生插件
├── examples/        # 脚本和原生模块示例
└── docs/            # 文档
```

### 开发与验证

[构建指南](../../README.md#build-and-test)列出依赖和预设，
[测试套件](../../script/test/README.md)说明如何运行回归测试和基准。

## 📄 许可证

项目自有代码采用 [Apache License 2.0](../../LICENSE)。
第三方组件见[第三方声明](../../THIRD_PARTY_NOTICES.md)。
