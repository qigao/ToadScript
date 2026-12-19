# Toad 语法特性分析

本文从当前 grammar、语言指南和测试覆盖出发，描述 Toad 已支持的语法面、语义边界和仍不应宣传为完成的部分。

## 语言定位

Toad 是一门支持渐进类型检查的嵌入式脚本语言，语法接近 TypeScript。

- C/JavaScript 风格块结构：`{ ... }`
- 动态类型变量：`var` / `let` / 隐式赋值
- 函数声明：`function name(args) { ... }`
- 现代表达式语法：箭头函数、解构、spread、optional chaining、pipe
- 类和接口支持泛型、继承、`super`、访问控制、访问器及重载。

主要适用场景是宿主嵌入式脚本、数据处理、量化金融和插件扩展，而不是独立应用运行时。

## 核心数据类型

| 类型 | 语法示例 | 说明 |
|---|---|---|
| number / integer | `42`, `3.14`, `1e10` | 数值计算主类型，布尔也按 `0/非0` 参与计算 |
| string | `"abc"`, `'abc'`, `` `abc` `` | UTF-8 字符串，支持模板字符串 token |
| vector | `[1, 2, 3]` | 数值数组，适合统计和 TA 运算 |
| list | `list("x", 1, map{})` | 异构集合 |
| map | `map{name: "Alice"}` | 键值结构 |
| object | parser 返回值 | 宿主模块产出的 plain record object |
| null | `null` | 空值 |
| class value / instance | `Counter`, `Counter(1)` | OOP 运行时值 |

类型内省函数包括 `typeof`、`is_number`、`is_string`、`is_vector`、`is_map`、`is_object`、`is_list`、`is_null`。

## 变量与赋值

支持三种常见写法：

```javascript
var x = 1;
let y = 2;
z = 3;
```

`var` 属于函数或脚本作用域。`let` 和 `const` 属于块作用域。
读取尚未初始化的块级声明会报错。`const` 需要初始值。

```javascript
const PI = 3.14159;
```

赋值能力包括：

- 普通赋值：`x = 1`
- 复合赋值：`x += 1`、`x -= 1`、`x *= 2`、`x /= 2`
- 索引赋值：`v[0] = 10`
- 解构赋值：

```javascript
var [a, b] = [10, 20];
var map{name, age} = map{name: "Alice", age: 30};
```

注意：`class` 和 `interface` 是语句级声明，不使用 `var` / `let` 前缀。

## 表达式与操作符

基础操作符：

- 算术：`+ - * / % ^`
- 比较：`== != < <= > >=`
- 逻辑：`and or not`，以及 `&& || !`
- 成员访问：`.`、`?.`
- 空值合并：`??`（只把 `null` 视为空值，并短路右侧）
- 索引和切片：`v[i]`、`v[start..end]`
- 三元表达式：`cond ? a : b`
- spread：`...xs`
- pipe：`value |> f(arg)`
- `instanceof`

示例：

```javascript
var label = score > 80 ? "A" : "B";
var city = user?.address?.city;
var timeout = configured ?? 30;
var out = [1, -2, 3] |> filter(x => x > 0) |> map(x => x * 10);
```

## 控制流

当前语法覆盖了主流脚本控制流：

```javascript
if (x > 0) {
    print("positive");
} else if (x == 0) {
    print("zero");
} else {
    print("negative");
}
```

循环：

```javascript
while (i < 10) { i += 1; }

do {
    i += 1;
} while (i < 10);

for (var i = 0; i < 10; i += 1) {
    if (i == 5) continue;
    if (i == 8) break;
}

for (x in [10, 20, 30]) {
    print(x);
}
```

`for`、`while`、`do...while` 和 `switch` 支持一个或多个标签。
`break name` 可以跳出指定语句，`continue name` 只能指向循环。
活动标签不能重名，跳转不能跨越函数边界。数值 Wasm 编译会拒绝带标签的跳转。

分支与异常：

```javascript
switch (status) {
    case 1: print("active");
    default: print("unknown");
}

try {
    if (b == 0) throw "division by zero";
} catch (e) {
    print(e);
}
```

## 函数与闭包

命名函数：

```javascript
function add(a, b) {
    return a + b;
}
```

匿名函数和箭头函数：

```javascript
var square = function(x) { return x * x; };
var double = x => x * 2;
var add = (a, b) => a + b;
var make = () => map{id: 1};
```

还支持默认参数、递归和闭包：

```javascript
function greet(name = "world") {
    return "hello " + name;
}

function makeCounter() {
    var count = 0;
    return function() {
        count += 1;
        return count;
    };
}
```

兼容旧式函数定义：

```javascript
f(x) = x * 2;
```

## 面向对象语法

OOP 是当前语法中较完整的一块。类和接口都是运行时值：

```javascript
interface Shape {
    area();
}

class Square implements Shape {
    private size = 0;
    protected static seed = 1;

    constructor(size) {
        this.size = size;
    }

    area() {
        return this.size * this.size;
    }

    static kind() {
        return "square";
    }
}

var s = new Square(4);
var ok = s instanceof Shape;
```

已支持的 OOP 语法：

- `class`
- `interface`
- `abstract class`
- `final class` / `final method` 语法节点
- `extends`
- `implements`
- interface 继承
- constructor
- 实例字段、静态字段
- 实例方法、静态方法
- `this`
- `super(...)`
- `super.method(...)`
- `super.field`
- `new Class(...)` 和 `Class(...)`
- `instanceof ClassOrInterface`
- `public` / `protected` / `private`
- 按参数个数重载
- 按 class/interface 参数类型重载
- class value alias：`Alias = Counter`

当前 OOP 约束：

- [属性访问器](language-guide.md#属性访问器)支持实例、静态成员、接口及 `super`。
  普通 `get()` 与 `set(value)` 仍可作为方法名。
- `_name` 私有约定仍保留兼容，但新代码应优先使用显式 `private` / `protected`。
- 实例、静态方法及 `super` 通过 AST 和共享调用帧执行。整数优先选择精确的 `int64` 重载。

[泛型类与方法](language-guide.md#泛型类与方法)支持构造参数推断、类型约束、
继承时的实参替换、访问器和静态泛型方法。类型信息跟随实例、闭包和
暂停的生成器，在同一个上下文中换一份脚本后仍然可用。

## 模块与类

当前[模块清单](../../modules/module.json)包含金融、时间序列和网络插件。
脚本通过 `import("name")` 加载插件，按命名空间调用函数。
宿主可以使用[类的 DataBind 元数据](../../script/src/databind/class_databind.h)
处理结构化值。计算属性不占用存储字段。

## 语法、验证和执行

解析器生成 AST，作用域和类型检查通过后交给解释器执行。
`toad_script_run`、有界缓存入口和 `toad_script_exec` 共用求值语义。
独立编译计划可以依次在不同上下文中执行。浏览器 AOT 只接收独立数值函数。

- [类型注解与枚举](language-guide.md#类型注解与枚举)涵盖结构化记录、泛型、
  字面量联合、交叉类型、映射类型、条件类型、可选元组元素和运行时检查。
- [类型谓词](language-guide.md#类型谓词)支持按实参位置收窄分支和数组筛选结果。
  [断言函数](language-guide.md#断言函数)在正常返回时验证条件并收窄类型。
  [解构赋值](language-guide.md#解构赋值)支持只读取同步生成器前缀以及关闭迭代器。
- [声明宿主输入](language-guide.md#声明宿主输入)使用 `declare const`，
  支持一条声明列出多个输入。同一份计划执行时会检查当前上下文的值。
- [声明宿主函数](language-guide.md#声明宿主函数)支持内联 `declare function`，
  调用前校验展开后的实际参数，调用后检查结果。
- [泛型回调与条件返回类型](language-guide.md#泛型回调与条件返回类型)支持在调用时
  计算签名中的条件、记录工具和映射类型，并从数组元素推断回调类型参数。
- [模板字面量类型与泛型键](language-guide.md#模板字面量类型与泛型键)支持从事件名提取字段名、
  批量改变键的大小写，并用 `K extends keyof T` 约束 `T[K]`。
- [迭代与异步任务](language-guide.md#迭代与异步任务)说明同步与异步生成器、
  `for await...of`、表达式、计算键与解构默认值中的 `yield`、提前关闭和任务所有权。
- [变量声明](language-guide.md#变量声明)支持同一声明中的多个名字和解构，
  [传统循环](language-guide.md#for-循环)支持多项初始化、更新及独立的迭代闭包。
- [集合类型](language-guide.md#集合类型)提供显式输入、映射结果和累加器类型。
  [链式任务](../advanced/tasks.md#回调类型与所有权)按实际分支检查异步回调完成后的结果。
- [测试和性能基准](../../script/test/README.md)分别检查解析、执行、
  生命周期、错误路径与四个执行入口的结果和耗时。

## 不应宣称完成的语法

以下能力目前不应当作为已完成语法宣传：

- 包管理器、REPL、调试器、profiler 等工具链能力

## 结论

当前能力覆盖渐进类型检查、词法闭包、结构化控制流、同步与异步生成器、集合操作、
模块及类。签名中的类型运算支持按调用参数选择条件分支、`infer` 类型提取和 `as` 键重映射。
递归别名与接口支持通过字段、数组、元组或字典构造有限数据，递归边须保持类型实参。
独立声明文件仍超出这个子集。

`async function` 已支持 Task 调度。调用返回
`AsyncHandle`，`await` 消费句柄并取得结果，或在等待方抛出任务异常。
具体契约见 [语言参考](../grammar.md#async-functions-and-await)。
