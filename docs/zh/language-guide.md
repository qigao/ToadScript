# Toad 语言指南

Toad 语法和语言特性完整参考。

---

## 目录

1. [数据类型](#数据类型)
2. [变量和常量](#变量和常量)
3. [运算符](#运算符)
4. [控制流](#控制流)
5. [函数](#函数)
6. [集合类型](#集合类型)
7. [面向对象编程](#面向对象编程)
8. [模块和导入](#模块和导入)
9. [高级特性](#高级特性)
10. [错误处理](#错误处理)
11. [安全限制](#安全限制)

---

## 数据类型

Toad 支持这些核心数据类型：

### 数字（Number）

64 位浮点数：

```javascript
var integer = 42;
var decimal = 3.14159;
var scientific = 1.5e10;
var negative = -273.15;
```

### 字符串（String）

UTF-8 编码字符串，支持单引号或双引号：

```javascript
var greeting = "Hello, World!";
var message = '单引号也可以';
var template = `模板字符串`;
```

### 正则表达式（RegExp）

正则可以使用 `regex.*` 函数、`RegExp(...)` 对象 API，或 `/pattern/flags`
字面量：

```javascript
var phone = /\d{3}-\d{4}/;
var ok = phone.test("555-1234");          // 1
var pos = phone.search("call 555-1234");  // 5
var info = phone.exec("call 555-1234");   // 返回匹配区间信息
var ci = /abc/i.test("ABC");              // 1
```

正则字面量在语法层映射为 `RegExp("pattern", "flags")`，因此与现有
`RegExp` 对象 API 共享同一运行时行为和限制。当前主要支持 `i` 标志用于
大小写不敏感匹配；模式内的字面量 `/` 需要写成 `\/`。普通除法表达式
仍写作 `10 / 2`。

### UUID

128 位 UUID 值，可由标准 UUID 字符串或生成函数得到：

```javascript
var id = uuid("01890f3e-5c5a-7cc2-9f2b-8b7f47f0c001");
var random_id = uuid4();
var ordered_id = uuid7();
uuid_string(id);    // "01890f3e-5c5a-7cc2-9f2b-8b7f47f0c001"
id.to_string();     // 同上
```

### 向量（Vector）

同构数字数组：

```javascript
var prices = [100, 102, 104, 103, 105];
var empty = [];
var range = [1, 2, 3, 4, 5];
```

### 映射（Map）

基于哈希表的键值对：

```javascript
var person = map{
    name: "Alice",
    age: 30,
    city: "NYC"
};

var nested = map{
    user: map{name: "Bob"},
    scores: [95, 87, 92]
};
```

### Plain Object

Plain object 是宿主返回的动态记录。脚本需要声明字段类型时可用类，
需要任意键值对时可用 `map`。

```javascript
class User {
    constructor(public name: string, public age: int64) {}
}
let user = new User("Alice", 30);
print(user.name);    // Alice
print(user["age"]);  // 30
```

### 日期时间（Datetime）

解析后的日期时间是原生 `datetime` 值：

```javascript
var dt = datetime("Sat, 04 Mar 2006 13:27:54 GMT");
dt.year;                 // 2006
datetime.to_time(dt);    // 1141478874
datetime_string(dt);     // RFC822/HTTP GMT 文本
```

### 日期、时间与时长（Date / Time / Duration）

需要原生值时使用 `date.parse`、`time.parse`、`duration.parse`。旧的
`date(str)` 仍返回 Unix timestamp：

```javascript
var d = date.parse("2026-06-28");
d.year;                  // 2026
date.to_string(d);       // "2026-06-28"

var t = time.parse("09:30:05.123");
t.hour;                  // 9
time.to_string(t);       // "09:30:05.123"

var span = duration.parse("1h30m5s250ms");
span.milliseconds;       // 5405250
duration.seconds(span);  // 5405.25
duration.to_string(span);// "1:30:05.250"
```

### Decimal

需要精确定点数时使用 `decimal.parse`，避免二进制浮点带来的精度问题：

```javascript
var price = decimal.parse("123.4500");
price.mantissa;              // 12345
price.scale;                 // 2
decimal.to_string(price);    // "123.45"
price.to_string();           // "123.45"
```

Decimal 比较前会规范化小数末尾 0，所以
`decimal.parse("123.4500") == decimal.parse("123.45")`。

### 列表（List）

异构集合（混合类型）：

```javascript
var mixed = list("hello", 42, [1, 2, 3], map{key: "value"});
var item = mixed[0];  // "hello"
```

### 空值（Null）

表示值的缺失：

```javascript
var empty = null;
var nothing = null;
```

### 内置常量

| 常量 | 值 | 说明 |
|----------|-------|-------------|
| `pi` | 3.14159265358979… | 圆周率 π |
| `e` | 2.71828182845904… | 自然常数 |
| `inf` | ∞ | 正无穷 |
| `nan` | NaN | 非数字 |
| `true` | 1.0 | 布尔真 |
| `false` | 0.0 | 布尔假 |
| `null` | null | 空值 |

### 类型内省

```javascript
typeof(42)          // "int64"
typeof(42.5)        // "number"
typeof(true)        // "bool"
typeof(bytes("Az")) // "bytes"
typeof(uuid4())     // "uuid"
typeof(datetime("Sat, 04 Mar 2006 13:27:54 GMT")) // "datetime"
typeof(date.parse("2026-06-28")) // "date"
typeof(time.parse("09:30:05"))   // "time"
typeof(duration.parse("1h"))     // "duration"
typeof(decimal.parse("123.45"))  // "decimal"
typeof("hello")     // "string"
typeof([1,2,3])     // "vector"
typeof(map{a: 1})   // "map"
typeof(null)        // "null"

is_number(42)       // 1 (true)
is_int64(42)        // 1 (true)
is_bool(true)       // 1 (true)
is_bytes(bytes("Az")) // 1 (true)
is_uuid(uuid4())    // 1 (true)
is_datetime(datetime("Sat, 04 Mar 2006 13:27:54 GMT")) // 1 (true)
is_date(date.parse("2026-06-28")) // 1 (true)
is_time(time.parse("09:30:05"))   // 1 (true)
is_duration(duration.parse("1h")) // 1 (true)
is_decimal(decimal.parse("123.45")) // 1 (true)
is_string("hi")     // 1 (true)
is_vector([1,2])    // 1 (true)
is_map(map{})       // 1 (true)
is_object(obj)      // plain object 时为 1
is_null(null)       // 1 (true)
```

---

## 变量和常量

### 变量声明

```javascript
// 使用 var 关键字
var x = 10;
var name = "Alice";

// 使用块级作用域的 let
let y = 20;
let message = "Hello";

// 不使用关键字（隐式声明）
z = 30;
```

`var` 属于函数或脚本作用域，初始化之前可读到 `null`。
`let` 和 `const` 在进入块时保留名称，初始化之前读写都会报错。
循环的 `let` 绑定按迭代分开，闭包会保留它捕获的那一次迭代的值。

同一声明中可以混用普通变量和解构模式。初始化从左到右执行，后面的词法名称
已经占用当前作用域。即使外层有 `b`，`let a = b, b = 1` 也会报错。
每个 `const` 都需要初始值。导出声明会导出解构在内的每个绑定名。

```typescript
let base: number = 40, fee = 2, answer = base + fee;
const [a, b] = [20, 1], doubled = 2 * (a + b);
```

### 常量

`const` 需要初始值。通过该绑定重新赋值或直接修改集合都会报错。

```javascript
const PI = 3.14159;
const MAX_SIZE = 1000;

// PI = 3.14;  // 错误：无法重新赋值常量
```

### 类型注解与枚举

```javascript
interface Box<T> { readonly value: T }
interface Quote extends Box<number> { fee?: number }
enum State { Open = 40, Done = 42 }
type Patch<T> = Partial<T>;
let base: Quote = {value: State.Open};
let patch: Patch<Quote> = {fee: 2};
let total: Quote["value"] = base.value + (patch.fee ?? 0);
let key: keyof typeof State = "Done";
assert(total === State[key]);
```

验证阶段检查已知类型、函数参数、返回值和可达分支。动态值经过显式注解时，
执行器会再次检查实际值。已保存的函数和捕获变量在源码替换后仍保留显式类型。
`number` 接受整数和浮点数。`typeof 1` 返回 `"int64"`，`typeof 1.0` 返回
`"number"`。整型数组可以用 `int64[]` 指定元素类型。

- 类型别名、接口、类、函数和方法可声明泛型及 `extends` 约束。接口支持多继承、可选成员、
  方法签名和重载。构造参数可以通过 `public`、`protected`、`private`、`readonly`
  声明属性，构造完成后检查本地接口规定的公共成员。
- `Partial<T>`、`Required<T>`、`Pick<T, K>`、`Omit<T, K>` 调整记录字段。
  `Record<K, V>` 用字符串字面量联合描述必需的键。`Record<string, V>`
  允许动态键并约束所有值。缺失的键可用 `??` 处理。
- `keyof T`、类型位置上的 `typeof name` 和 `T["key"]` 查询已知类型。
  `T[number]` 获取元组或数组的元素类型。开放的泛型参数只支持部分类型运算。
- `as T` 校验给定类型，`satisfies T` 校验后保留原始推断结果。后缀 `!`
  在运行时遇到 `null` 会抛出错误。`Readonly<T>` 保护顶层成员，
  `as const` 还会保留字面量和嵌套只读约束。
- 枚举支持整数、字符串、自动递增和引用前面的成员。整数支持反向查找。
  `State.Done` 既能表示值，也能出现在类型位置。
- `const enum` 只允许通过点号或字符串字面量读取成员。检查器把成员直接替换为
  整数或字符串，闭包能保留替换后的值。它支持 `keyof typeof` 类型查询，没有
  运行时枚举表。动态索引、反查、写入和导出整个枚举值都会报错。

```javascript
const enum Stage { Open = 40, Busy, Done, Label = "done" }
let answer: Stage.Done = Stage["Done"];
let label: Stage = Stage.Label;
```

### 递归数据类型

记录、数组、元组和字符串字典可以引用自身，也可以经另一条类型别名或接口声明
间接引用自身。访问可选的后继字段之前先判断它是否存在。

```typescript
interface Link {
    value: number;
    next?: Link;
}
function sum(node: Link): number {
    if (!node.next) return node.value;
    return node.value + sum(node.next);
}
let answer = sum({value: 40, next: {value: 2}});  // 42
```

递归引用必须保留类型实参。`type Tree<T> = {value: T, children: Tree<T>[]};`
可以通过检查，改用 `Tree<T[]>` 会改变类型实参。`type Loop = Loop | null;`
缺少容器边界，和 `extends` 的循环继承一样会在编译时被拒绝。

运行时单次检查最多嵌套 96 层类型，联合分支也计入层数，最多经过 65,536 次
递归引用。没有终点的循环链表达到上限时会抛出可捕获的类型错误。

### 类型谓词

函数、箭头函数和方法可用 `x is T` 标注布尔返回值。`x` 必须是一个有名字的普通参数。
当条件直接调用谓词并传入变量时，检查器会收窄真假分支中的变量类型，也能处理提前返回。

```javascript
function word(x: unknown): x is string {
    return typeof x == "string";
}
function size(x: number | string): number {
    if (!word(x)) return x;
    return x.length;
}
let values: (number | string)[] = [40, "ok"];
let words: string[] = values.filter(word);
let answer = size(values[0]) + size(words[0]);
```

当谓词判断第一个回调参数时，`filter`、`find` 和 `findLast` 会收窄结果类型。
查找不到时仍返回 `null`。运行时根据函数入口处的实参检查返回值，真假两种结果都需要一致。
例如，声明为 `x is string` 的函数若对空字符串返回 `false`，调用会报类型错误。
如果还要排除空字符串，可以使用普通的布尔过滤条件。

### 断言函数

`asserts x is T` 在函数正常返回后将实参收窄到 `T`。`asserts condition` 表示条件
成立。断言函数的结果类型为 `void`，调用成功得到 `null`，函数自己抛出的错误原样传递。

```javascript
function requireText(x: unknown): asserts x is string {
    if (typeof x != "string") throw "expected text";
}
function ensure(ok: boolean): asserts ok {
    if (!ok) throw "condition failed";
}
function total(x: unknown, n: number | null): number {
    requireText(x);
    ensure(n !== null);
    return x.length + n;
}
let answer = total("ok", 40);
```

运行时在正常返回时检查传入的原值。给局部参数重新赋值不会改变检查对象。
普通记录按值传递，共享类实例的字段更新可见。可选调用、目标参数之前的展开和
之后可能产生副作用的参数都会阻止收窄。变量重新赋值会使之前的判断失效。

### 类型运算与默认参数

```javascript
type QuoteRow<T = number> = {readonly base: T; fee?: T};
type Editable<T> = {-readonly [K in keyof T]-?: T[K]};
type Payload<T> = T extends {value: any} ? T["value"] : never;
type Reply = {value: QuoteRow} | {error: string};
let row: Editable<Payload<Reply>> = {base: 40, fee: 2};
row.base += row.fee;
function add(label: string, ...values: number[]): number {
    return values[0] + values[1];
}
let args: Parameters<typeof add> = ["total", row.base, 0];
let answer: ReturnType<typeof add> = add(...args);
```

- `A & B` 要求同时满足两种类型，优先级高于 `|`。记录中的同名字段需要同时满足
  两边的约束，必需或只读标记会保留。联合类型的 `keyof` 只包含共有字段。
- `T extends U ? X : Y` 按可赋值性选择分支。单独的类型参数 `T` 对联合成员
  逐一判断，分支内可使用当前成员的字段。用 `[T] extends [U]` 判断整个联合。
- `{[K in Keys]: V}` 为每个字符串字面量键计算值类型。`{[K in keyof T]: T[K]}`
  保留字段的只读和可选标记。`readonly` 与 `?` 添加标记，`-readonly` 与 `-?`
  移除标记。`{[key: string]: V}` 和 `Record<string, V>` 都描述开放字典。
- `Extract<T, U>` 保留能赋给 `U` 的成员，`Exclude<T, U>` 去掉这些成员。
  `NonNullable<T>` 去掉 `null`，`Awaited<T>` 逐层取出 `Promise` 的结果类型。
  `Parameters<F>` 和 `ReturnType<F>` 分别提取参数元组和返回值类型。
- `[id: number, label?: string]` 的第二项可省略。读取缺省位置得到 `null`，
  访问声明范围外的位置会报错。`[tag: string, ...values: int64[]]` 允许追加整数。
  `push` 在写入前检查整批参数，`pop` 不能删除必需的前缀。标签只用于说明位置。
- 默认类型参数写在末尾，可以引用前面的参数，例如 `<T = number, U = T[]>`。
  调用时省略全部类型实参会优先推断。显式传入部分类型实参时，其余参数使用默认值。
  类型约束对三种来源都生效。类型别名中的自由名称按声明位置解析。
- 类型展开和持久化复制各有 65,536 个节点的预算，生成的文本按字节数折算。
  类型嵌套上限为 96 层。
  暂不支持独立的声明文件。

条件类型可以用 `infer` 提取字段类型、数组元素、元组尾部、函数参数或返回值，
以及泛型实参。推断出的名称仅在匹配成功的分支中有效。`infer N extends number`
要求候选类型能赋给 `number`。同名候选合并为联合类型，失败分支不贡献候选。

```javascript
type Amount<T> = T extends {value: infer N extends number} ? N : never;
type Totals<T> = {
    [K in keyof T as K extends "label" ? never : K]: Amount<T[K]>
};
type Quote = {label: string; base: {value: 40}; fee: {value: 2}};
let totals: Totals<Quote> = {base: 40, fee: 2};
let answer = totals.base + totals.fee;
```

映射中的 `as` 决定输出字段名，值表达式仍使用原来的键。结果为 `never` 时
移除该字段，字符串字面量联合可以生成多个字段。重名字段的值类型取联合。
只要有一个来源必填或只读，就保留相应限制。显式修饰符可以调整这些限制。

### 声明宿主输入

`declare const` 用于宿主、先前脚本或外层作用域已经提供的值。声明对整个块可见，
每个名字都需要类型，不能带初始值。声明本身不占用运行时变量槽。
读取时查找当前绑定并检查类型。缺少变量或数据不匹配时，读取会报错。

```typescript
let samples = [19, 21], fee = 2;
{
    declare const samples: number[], fee: number;
    answer = samples.reduce<number>((s, n) => s + n, fee);
}
```

嵌入时可以在执行编译计划前用 `toad_script_bind_vec` 和 `toad_script_bind_num`
提供输入。保存的函数和生成器会保留读取点的约束。不能重新绑定声明的名字或直接
修改其集合内容，普通局部副本有独立的绑定。反复读取大向量时，每次检查都要
访问所有元素。可以在进入循环前先读入一个局部变量。

### 声明宿主函数

`declare function` 给宿主、内置函数或先前脚本提供的具名函数添加签名。
声明在整个块内可见，不创建运行时绑定。宿主用 `toad_script_bind_func`
注册实现。同一执行计划在不同上下文中分别查找对应的实现。

```javascript
declare function abs(value: number): number;
let values: Parameters<typeof abs> = [-42];
let answer: ReturnType<typeof abs> = abs(...values);
```

支持泛型、可选参数、末尾剩余数组、谓词和断言。展开实参后，运行时先检查数量
和类型，再调用函数并核对返回值。声明为 `void` 会丢弃结果。宿主函数通过名称
直接调用，作为回调时可写 `values.map(x => abs(x))`。声明限当前脚本，不加载
`.d.ts` 文件。

### 泛型回调与条件返回类型

泛型函数、方法和可调用类型的签名可以引用记录工具类型、交叉、条件及映射类型。
如果操作需要知道实参的具体结构，检查器会在调用时计算。动态参数和返回值还要
通过该次调用的运行时检查。

数组方法、`Array.from` 和 `sort` 根据回调能接收的元素、下标或累加器类型推断泛型参数。
每个调用点独立保存实参。匹配 `T | null` 时先去掉已有的 `null` 分支，再推断 `T`。
下面的 `answer` 为 42。

```javascript
function present<T>(x: T | null): x is T {
    return x != null;
}
function amount<T>(row: T): T extends {value: infer V} ? V : never {
    return row.value;
}
function copyFields<T>(row: T): {[K in keyof T]: T[K]} {
    return row;
}

let input: ({value: number} | null)[] = [{value: 40}, null, {value: 2}];
let rows = input.filter(present).map(copyFields);
let values: number[] = Array.from(rows, amount);
let answer = values[0] + values[1];
```

`amount` 的 `V` 只在匹配成功的分支有效。只有选中该分支才需要读取相应的字段类型。
如果函数总是返回同一个字面量，而某个可达分支明确要求其他值，检查器会拒绝该函数。
依赖运行时数据的返回值按当前调用选中的结果类型检查。同一上下文的后续脚本也可以
复用有显式类型注解的数组和已定义的泛型回调。

### 模板字面量类型与泛型键

```javascript
type Getters<T> = {[K in keyof T as `get${Capitalize<K>}`]: T[K]};
type EventKey<S> = S extends `${infer K}Changed` ? K : never;

function read<T, K extends keyof T>(obj: T, key: K): T[K] {
    return obj[key];
}

let row = {amount: 42, name: "box"};
let key: EventKey<"amountChanged"> = "amount";
let view: Getters<typeof row> = {getAmount: read(row, key), getName: read(row, "name")};
let answer: number = view.getAmount;
```

`K extends keyof T` 要求键名存在于对象中。调用时，`T[K]` 会解析成对应字段的类型。
闭包和暂停的生成器都保留各自的绑定。数组使用整数下标，固定元组只能使用声明过的位置。

模板字面量类型能组合多个联合类型。例如 `` `id-${1 | 2}-${boolean}` `` 展开为四种字符串。
`string` 和 `number` 插值会保留匹配规则，动态输入也要通过检查。`number` 支持带正负号、
小数点和指数的十进制文本，`int64` 要求整数且不能越界。`Uppercase`、`Lowercase`、
`Capitalize` 和 `Uncapitalize` 与字符串模块共用 ASCII 和 Latin-1 的大小写映射。

末尾的固定文本必须与字符串结尾匹配。中间分隔符取首次出现的位置。
相邻的两个捕获之间没有分隔符时，左边取一个 UTF-8 码点。
`infer N extends number` 和 `infer B extends boolean` 可将匹配的文本转换为字面量类型。

### 赋值运算符

```javascript
x = 10;      // 简单赋值
x += 5;      // x = x + 5  (15)
x -= 3;      // x = x - 3  (12)
x *= 2;      // x = x * 2  (24)
x /= 4;      // x = x / 4  (6)
```

### 解构赋值

从向量和映射中提取值：

```javascript
// 向量解构
var [a, b, c] = [10, 20, 30];
// a = 10, b = 20, c = 30

// 跳过元素
var [first, , third] = [1, 2, 3];
// first = 1, third = 3

// 剩余参数
var [head, ...tail] = [1, 2, 3, 4, 5];
// head = 1, tail = [2, 3, 4, 5]

// 映射解构
var map{name, age} = map{name: "Alice", age: 30};
// name = "Alice", age = 30

// 嵌套解构
var [[x, y], z] = [[1, 2], 3];
// x = 1, y = 2, z = 3
```

数组模式也可按 Unicode 码点读取字符串，或读取集合、类型化数组和同步生成器。
跳过一个位置会消费一项，只有 `...tail` 会读取剩余全部元素。
取完指定前缀后会关闭迭代器，空模式 `[]` 也会执行关闭。生成器最终的返回值不会填充缺失项。
异步生成器使用 `for await...of`。

```javascript
let closed = 0;
function* rows() {
    try {
        yield 40;
        yield 100;
    } finally {
        closed++;
    }
}
let [head] = rows();
let answer = head + closed + 1;
```

上例中 `head` 为 40，执行下一条语句之前生成器已运行 `finally`，无需读取第二项。
字段或元素缺失时才执行默认表达式，显式的 `null` 会保留。
给已有变量解构赋值时，先暂存结果，等匹配和关闭都成功后再写入。
默认表达式已经发生的副作用会保留。

---

## 运算符

### 算术运算符

```javascript
x + y    // 加法
x - y    // 减法
x * y    // 乘法
x / y    // 除法
x % y    // 取模
x ^ y    // 幂运算
```

### 比较运算符

```javascript
x == y   // 等于
x != y   // 不等于
x < y    // 小于
x <= y   // 小于等于
x > y    // 大于
x >= y   // 大于等于
```

### 逻辑运算符

```javascript
// 单词形式
x and y  // 逻辑与
x or y   // 逻辑或
not x    // 逻辑非

// 符号形式（等价）
x && y   // 逻辑与
x || y   // 逻辑或
!x       // 逻辑非
```

### 特殊运算符

#### 三元运算符

```javascript
var result = condition ? value_if_true : value_if_false;

var status = age >= 18 ? "成年人" : "未成年";
```

#### 管道操作符

将值作为第一个参数传递给下一个函数：

```javascript
// 传统嵌套
var result = sum(filter(map(data, f), g));

// 使用管道操作符
var result = data |> map(f) |> filter(g) |> sum();

// 实际示例
prices |> ta.sma(20) |> ta.rsi(14);
// 等价于：ta.rsi(ta.sma(prices, 20), 14)
```

#### 可选链

安全的属性访问，返回 null 而不是错误：

```javascript
var user = map{
    name: "Alice",
    address: map{city: "NYC"}
};

var city = user?.address?.city;  // "NYC"
var zip = user?.address?.zip;    // null（无错误）

var missing = null;
var value = missing?.property;   // null（无错误）
```

#### 空值合并

`??` 只把 `null` 视为空值，并且会短路右侧表达式；`0`、`false` 和空字符串都会被保留。它与返回布尔结果的逻辑 `or` 不等价。

```javascript
var configured = null;
var timeout = configured ?? 30;  // 30
var zero = 0 ?? 30;              // 0
```

#### 展开运算符

在函数调用或数组字面量中展开元素：

```javascript
var arr = [2, 3, 4];
sum(1, ...arr, 5);  // sum(1, 2, 3, 4, 5)

var combined = [1, ...arr, 5];  // [1, 2, 3, 4, 5]
```

---

## 控制流

### If 语句

```javascript
if (condition) {
    // 代码
}

if (condition) {
    // 代码
} else {
    // 代码
}

if (condition1) {
    // 代码
} else if (condition2) {
    // 代码
} else {
    // 代码
}
```

### While 循环

```javascript
var i = 0;
while (i < 10) {
    print(i);
    i += 1;
}
```

### Do-While 循环

```javascript
var i = 0;
do {
    print(i);
    i += 1;
} while (i < 10);
```

### For 循环

```javascript
// 传统 for 循环
for (var i = 0; i < 10; i += 1) {
    print(i);
}

// For-in 循环（遍历向量）
for (item in [10, 20, 30]) {
    print(item);
}
```

传统 `for` 的初始化部分可写多个声明或多个表达式，更新部分可写多个表达式，
均按书写顺序执行。初始化时创建的闭包保留初始绑定，每次迭代都有独立的一组
`let` 绑定。逗号在这里分隔循环头的条目，普通表达式不支持逗号运算符。

```typescript
let answer = 0;
for (let i = 0, j = 20; i < 2; i++, j++) {
    answer += i + j;
}
```

### Switch 语句

```javascript
switch (status) {
    case 1:
        print("活跃");
    case 2:
        print("待处理");
    case 3:
        print("非活跃");
    default:
        print("未知");
}
```

### Break 和 Continue

```javascript
for (var i = 0; i < 10; i += 1) {
    if (i == 5) continue;  // 跳过 5
    if (i == 8) break;     // 在 8 处停止
    print(i);
}
```

用 `break 标签` 退出外层循环或 `switch`，用 `continue 标签` 进入外层循环的
下一次迭代。标签和跳转关键字要写在同一行。一条语句可有多个标签，标签只在
所在函数内有效。跳转途中会执行 `finally`，并关闭已退出循环的迭代器，
包括 `for await...of` 使用的异步迭代器。

```javascript
let answer = 0;
outer: for (let i = 0; i < 4; i++) {
    for (const n of [20, 1, 100]) {
        if (i == 2) break outer;
        if (n == 100) continue outer;
        answer += n;
    }
}
print(answer); // 42
```

---

## 函数

### 函数定义

```javascript
function add(a, b) {
    return a + b;
}

var result = add(5, 3);  // 8
```

### 简写函数定义

```javascript
// 使用赋值语法
square(x) = x * x;
area(w, h) = w * h;

var result = square(5);  // 25
```

### 匿名函数

```javascript
var multiply = function(a, b) {
    return a * b;
};

var result = multiply(4, 5);  // 20
```

### 箭头函数（Lambda）

```javascript
// 单表达式（隐式返回）
var double = (x) => x * 2;
var add = (a, b) => a + b;

// 无参数
var getPI = () => 3.14159;

// 块体（显式返回）
var complex = (x) => {
    var temp = x * 2;
    return temp + 1;
};

// 使用
var result = double(5);  // 10
```

### 默认参数

```javascript
function greet(name = "World", greeting = "Hello") {
    return greeting + ", " + name + "!";
}

greet();                    // "Hello, World!"
greet("Alice");             // "Hello, Alice!"
greet("Bob", "Hi");         // "Hi, Bob!"
```

### 可变参数函数

函数可以接受可变数量的参数：

```javascript
function sum_all(...args) {
    var total = 0;
    for (arg in args) {
        total += arg;
    }
    return total;
}

sum_all(1, 2, 3);        // 6
sum_all(1, 2, 3, 4, 5);  // 15
```

### 递归

```javascript
function factorial(n) {
    if (n <= 1) return 1;
    return n * factorial(n - 1);
}

factorial(5);  // 120

function fibonacci(n) {
    if (n <= 1) return n;
    return fibonacci(n - 1) + fibonacci(n - 2);
}

fibonacci(10);  // 55
```

### 闭包

函数可以捕获外部作用域的变量：

```javascript
function makeCounter() {
    var count = 0;
    return function() {
        count += 1;
        return count;
    };
}

var counter = makeCounter();
counter();  // 1
counter();  // 2
counter();  // 3
```

---

### 迭代与异步任务

```javascript
function* prices(): Generator<number> {
    try {
        yield 40;
        yield* [2, 3];
    } finally {
        cleaned = true;
    }
}
let stream = prices();
let total = 0;
for (const price of stream) {
    total += price;
    if (total >= 42) break;
}
```

同步生成器支持 `next`、`throw` 和 `return`。对于 `Generator<Y, R, N>`，
检查 `step.done` 可以区分 `step.value` 的产出类型 `Y` 和完成类型 `R`。
`for...of` 提前退出时关闭生成器并执行清理。直接丢弃实例只释放资源。
字符串迭代按完整 UTF-8 字符前进，字符串索引和切片使用字节偏移。

`yield` 可以出现在算术表达式、实参、展开、字面量、计算键、循环头和 `case` 标签中。
恢复后继续使用已求值的操作数。短路跳过的表达式不会暂停。下例第一次传入索引，
第二次传入增量。暂停时替换已选中的容器会使写入失败。

```javascript
function* adjust(): Generator<number, number, number> {
    let row = {amounts: [40]};
    row.amounts[yield 0] += yield 40;
    return row.amounts[0];
}
let edits = adjust();
edits.next();                       // {done: false, value: 0}
edits.next(0);                      // {done: false, value: 40}
let answer = edits.next(2).value;   // 42
```

函数参数默认值不能暂停。函数体里的解构默认值支持 `yield`，仅在字段或元素缺失时执行。
显式传入的 `null` 算已有值。解构源只求值一次，后面的声明可读取前面已绑定的变量。
对已有变量解构赋值时，先暂存全部结果，完成匹配后再写入。

```javascript
function* fill(): Generator<number, number, number> {
    const {base, fee = yield base} = {base: 40};
    return base + fee;
}
let request = fill();
request.next();
let answer = request.next(2).value;
```

类和对象简写都支持 `*items()`、`async read()` 和 `async *rows()`。
名为 `async()` 的普通方法仍然有效。

```javascript
async function* amounts(): AsyncGenerator<number> {
    yield Promise.resolve(40);
    yield* [2, 3];
}
let answer = 0;
for await (const amount of amounts()) {
    answer += amount;
    if (answer >= 42) break;
}
```

启用调度器后，调用 `async function*` 创建一个尚未开始执行的迭代器。
每次 `next(input?)`、`throw(reason)` 或 `return(value?)` 提交一个任务，
返回只能消费一次的句柄。`await` 取回 `{done, value}`。同一迭代器按提交顺序执行，
提交时保存输入。`AsyncGenerator<Y, R, N>` 分别约束产出、返回和传入的类型。
`yield` 与 `return` 会先等待异步句柄，再检查值的类型。

`for await...of` 还可逐项等待同步集合或同步生成器中的异步句柄。
循环提前退出时等待生成器关闭。异步生成器中的 `yield*` 既能委托给同步迭代器，
也能委托给异步迭代器。普通 `for...of` 和展开语法要求同步来源。
每个请求和它等待的子任务都要占用任务槽。

### Promise 构造与等待

`new Promise<T>(executor)` 立即调用执行器，可以保存回调供以后使用。
首次完成、拒绝或未捕获的异常决定结果。传给 `resolve` 的异步句柄会被接管，
完成后检查其结果是否符合 `T`。也可以省略构造器的类型实参，让变量、函数参数
或返回值上的 `Promise<T>` 提供类型。

```typescript
let pending = new Promise<number>((resolve, reject) => {
    timer.after(1, () => resolve(40));
});
let pair = await Promise.all<[number, number]>([pending, 2]);
let answer = pair[0] + pair[1];  // 42
```

静态方法支持一个可选类型实参。`Promise.all<number>(items)` 逐项检查，
`Promise.all<[number, string]>(pair)` 按元组位置检查。未完成的构造器占用
一个任务槽。取消后可用 `try` 中的 `await` 回收结果。异步执行器另占一个
自动回收的任务槽，执行器的未捕获异常会拒绝尚未完成的结果。

异步函数交给任务调度器执行。`await` 消费一次句柄，组合操作包括
`Promise.all`、`allSettled`、`race`、`any` 以及 `then`、`catch`、`finally`。
检查 `allSettled` 返回项的 `status` 可以区分成功值和拒绝原因。参见[异步任务](../advanced/tasks.md)。

`then<Ok, Recovery>` 分别约束成功回调和错误恢复回调的结果。也可以只写
`then<Ok>` 或 `catch<Recovery>`。回调返回句柄时，先等待它完成，再检查结果。
省略成功回调或传入 `null` 时，原值也要满足显式指定的 `Ok`。没有恢复回调时保留
原拒绝原因。指定类型时要逐个传入回调。`finally` 不接受类型实参，清理成功后保留原结果。

```typescript
function keep<T>(value: T): T { return value; }
let amount = await Promise.resolve(40).then<number>(keep);
let fee = await Promise.reject("missing").catch<number>(() => 2);
let answer = amount + fee;
```

## 集合类型

向量和列表共用 `map`、`filter`、`reduce`、`reduceRight`、`some`、`every`、
`find`、`findLast` 和查找下标等方法。`flat`、`flatMap`、`concat`、`toReversed`
返回新序列。`sort` 和 `toSorted` 返回稳定排序的副本，比较函数必须返回有限数值。

```javascript
let prices = Object.fromEntries([["book", 40], ["pen", 2]]);
let values = Array.from(Object.values(prices));
let total = values.reduce((s, n) => s + n, 0);
```

`Object.entries`、`keys`、`values` 返回快照。`Object.hasOwn` 区分缺失键和
值为 `null` 的键。映射的遍历顺序没有保证。参见[完整集合方法](../language-guide.md#array-methods)。

`Array.of<T>` 检查所有实参，包括展开的元素。`Array.from<T>` 在迭代时检查输入，
带映射函数的 `Array.from<T, U>` 逐项检查输入 `T` 和输出 `U`。
`map<U>`、`flatMap<U>` 约束输出元素，`reduce<U>`、`reduceRight<U>` 要传入
累加器初始值。检查失败时立即结束，不再执行下一次回调。

```typescript
let prices = Array.of<number>(20, 1);
let amounts = Array.from<number, number>(prices, n => 2 * n);
let answer = amounts.map<number>(n => n).reduce<number>((s, n) => s + n, 0);
```

### 向量操作

```javascript
var v = [10, 20, 30, 40, 50];

// 索引（从 0 开始）
v[0]       // 10
v[4]       // 50

// 切片（不包含结束位置）
v[1..4]    // [20, 30, 40]
v[0..2]    // [10, 20]

// 长度
len(v)     // 5
v.length() // 5（点号风格）

// 聚合
sum(v)     // 150
avg(v)     // 30
min(v)     // 10
max(v)     // 50

// 点号风格（等价）
v.sum()    // 150
v.avg()    // 30
v.min()    // 10
v.max()    // 50

// 修改操作
v.push(60);        // v = [10, 20, 30, 40, 50, 60]
var last = v.pop(); // last = 60, v = [10, 20, 30, 40, 50]

// 排序
var sorted = sort(v);  // 返回排序副本
v.sort();              // 返回排序副本

// 搜索
v.indexOf(30);         // 2
vector_find_value(v, 30);     // 2（第一次出现）
vector_find_all(v, 30);       // [2]（所有出现位置）

// 反转
v.reverse();           // 返回反转副本
```

### 向量算术

元素级操作，支持标量广播：

```javascript
[1, 2, 3] + [4, 5, 6]  // [5, 7, 9]
[1, 2, 3] * 10          // [10, 20, 30]
[10, 20] - [3, 4]       // [7, 16]
[2, 4, 6] / 2           // [1, 2, 3]
```

### 字符串操作

```javascript
var s = "Hello World";

// 大小写转换
s.lower()              // "hello world"
s.upper()              // "HELLO WORLD"

// 修剪
"  hello  ".trim()     // "hello"
"  hello".ltrim()      // "hello"
"hello  ".rtrim()      // "hello"

// 搜索
s.contains("World")    // 1 (true)
s.indexOf("World")     // 6
s.starts_with("Hello") // 1 (true)
s.ends_with("World")   // 1 (true)

// 子串
s.substr(0, 5)         // "Hello"
s[0..5]                // "Hello"（切片）

// 替换
s.replace("World", "Toad")  // "Hello Toad"

// 长度
s.length()             // 11
len(s)                 // 11

// 反转
s.reverse()            // "dlroW olleH"

// 分割
"a,b,c".split(",")     // ["a", "b", "c"]（返回向量）
```

### 映射操作

```javascript
var m = map{name: "Alice", age: 30, city: "NYC"};

// 访问
m.name                 // "Alice"
m["age"]               // 30

// 检查存在
m.has("city")          // 1 (true)
m.has("country")       // 0 (false)

// 获取键
m.keys()               // ["name", "age", "city"]

// 大小
m.size()               // 3

// 删除
m.delete("city");      // 移除 "city" 键
```

### 列表操作

```javascript
var lst = list("hello", 42, [1, 2, 3]);

// 索引
lst[0]                 // "hello"
lst[1]                 // 42
lst[2]                 // [1, 2, 3]

// 长度
len(lst)               // 3
lst.length()           // 3
```

---

## 面向对象编程

Toad 支持基于类的 OOP。`class` 和 `interface` 是语句级声明，不使用 `var` / `let` 前缀。

```javascript
class Counter {
    private value = 0;
    protected static seed = 10;

    constructor(start) {
        this.value = start;
    }

    add(delta) {
        this.value = this.value + delta;
        return this.value;
    }

    static base() {
        return Counter.seed;
    }
}

var c = Counter(40);
var result = c.add(2);  // 42
```

类是运行时值。`Alias = Counter` 会让 `Alias` 引用同一个类对象，因此静态字段共享，`Alias(...)`、`new Alias(...)` 和 `instanceof Alias` 都按别名指向的类值执行。

继承使用 `extends`、`super(...)` 和 `super.method(...)`：

```javascript
class Base {
    constructor(value) { this.value = value; }
    get() { return this.value; }
}

class Child extends Base {
    constructor(value) { super(value + 1); }
    get() { return super.get() + 1; }
}
```

类体可以声明实例字段和静态字段。未写初始化表达式的字段初始值为 `null`。访问控制默认为 `public`；`protected` 允许声明类和子类访问；`private` 只允许声明类访问。

```javascript
class Box {
    value;                 // public，初始值 null
    private secret = 40;
    protected static seed = 2;

    get() {
        return this.secret + Box.seed;
    }
}
```

接口支持 `implements` 和接口继承：

```javascript
interface Shape {
    area();
}

interface NamedShape extends Shape {
    label();
}

class Square implements NamedShape {
    size = 0;

    constructor(size) { this.size = size; }
    area() { return this.size * this.size; }
    label() { return "square"; }
}
```

接口也可以声明静态方法契约。实现类可以直接提供该静态方法，也可以从父类继承。

方法支持按参数个数重载，也支持按声明的类/接口参数类型重载：

```javascript
class Printer {
    print() { return 1; }
    print(x) { return x + 1; }
    print(x: Shape) { return x.area(); }
}
```

### 泛型类与方法

```javascript
class Cell<T> {
    constructor(public value: T) {}
    read(): T { return this.value; }
    map<U>(f: (x: T) => U): Cell<U> {
        return new Cell<U>(f(this.value));
    }
}
class Numbers extends Cell<int64[]> {}
let data = new Numbers([40, 2]);
let sum = data.map<number>(xs => xs[0] + xs[1]);
let answer: number = sum.read();
```

构造参数可以推断类型实参。`new Cell(42)` 推断为 `Cell<number>`，
要保留整数约束可写 `new Cell<int64>(42)`。如果没有约束、默认值或推断来源，须显式传入类的类型参数。
同一个可变类的类型实参需要双向兼容。每个实例分别保存字段、方法与接口的类型约束。
子类可以重排、改名或嵌套基类实参。实例方法、静态方法、抽象方法和接口方法都能
单独声明类型参数。静态成员不能引用类的类型参数。构造函数共用类参数，访问器没有自己的类型参数。

```javascript
interface Lookup<T> {
    get<K extends keyof T>(row: T, key: K): T[K];
}

class Reader<T> implements Lookup<T> {
    get<P extends keyof T>(row: T, key: P): T[P] {
        return row[key];
    }
}

type Row = {amount: number; label: string};
type Identity = <T>(value: T) => T;
let id: Identity = <U>(value: U): U => value;
let reader: Lookup<Row> = new Reader<Row>();
let answer = id(reader.get({amount: 42, label: "box"}, "amount"));
```

泛型方法和函数类型按声明顺序对应类型参数。上例中的 `P` 对应接口中的 `K`。
实现必须接受声明允许的所有类型。通过接口调用时，省略的类型参数使用接口声明的默认值。

### 实例字段初始化

```javascript
class Counter {
    start = 40;
    next = this.start + 1;
    bump = () => ++this.next;
}
let a = new Counter();
let b = new Counter();
let advance = a.bump;
let answer = advance();
assert(b.next === 41);
```

创建实例时先复制普通字段的默认值，再按基类到子类的声明顺序逐个求值
使用 `this` 或 `super` 的字段、箭头函数字段及泛型类的实例字段。
这些初始化先于构造函数体和参数属性赋值。取出箭头函数后仍保留原来的接收者。

### 属性访问器

getter 不接受参数，每条正常返回路径都要有值。setter 接受一个必填参数，
不能返回结果值。省略 setter 参数类型时，使用同名 getter 声明的返回类型。

```javascript
interface Amount { get value(): number; set value(next: number); }
class Balance implements Amount {
    constructor(private cents: number) {}
    get value(): number { return this.cents; }
    set value(next: number) { this.cents = next; }
}
let balance: Amount = new Balance(40);
balance.value += 2;
let answer = balance["value"];
```

上例得到 `42`。直接赋值只调用 setter，复合赋值读取和写入各一次。
条件赋值无需写入时会跳过右侧表达式和 setter。方括号、`static`、
`super` 和访问修饰符遵循相同规则。只有 getter 时属性只读，只有
setter 时属性只写。`get()` 和 `set(v)` 仍然是普通方法。

结构检查只比较公开签名，读取时再按接口检查实际返回值。
类也可以用同类型的存储字段实现接口属性。

### 成员访问

- 方法可按参数个数、标量类型、类或接口类型重载。
- `_name` 私有约定仍用于动态字段和动态方法，但新代码优先使用显式 `private` / `protected`。
- 源码、缓存和编译计划通过同一个 AST 解释器执行 OOP 操作。

---

## 模块和导入

### 加载模块

```javascript
import("ta");
import("ts");
import("net");
import("fin");
```

### 模块命名空间

使用插件注册的命名空间调用函数。

```javascript
import("ta");
let averages = ta.sma([10, 12, 14, 16], 3);
print(averages[3]); // 14
```

### 内置函数（无需导入）

这些函数全局可用：

```javascript
// 数学
sin(x), cos(x), sqrt(x), abs(x), log(x)

// 字符串
lower(s), upper(s), trim(s), substr(s, start, len)

// 向量
sum(v), avg(v), min(v), max(v), len(v)

// 文件 I/O
read_file(path), write_file(path, content), copy_file(src, dst)
file_exists(path), file_size(path)
file_truncate(path, length)
listdir(path), glob(pattern), mkdir_recursive(path), rmdir_recursive(path)

// 日期/时间
now(), date(str), date_utc(str)
format_date(timestamp), format_date_utc(timestamp)

// 平台
os_name(), pid(), uptime_ms(), monotonic_ms()
```

文件与路径内建函数基于 Salts `turbo_fs`。日期格式化、本地时间与 UTC
转换基于 Salts platform datetime helpers。原生 temporal 值由
`datetime.parse()`、`date.parse()`、`time.parse()`、`duration.parse()` 提供。

### 导入脚本

加载其他 Toad 文件：

脚本导入路径统一使用区分大小写的 `.toad` 后缀。迁移时请重命名旧 `.tbs`
文件并更新导入路径；`import()` 和 `import_module()` 不再将旧后缀识别为脚本。

```javascript
// utils.toad
function helper(x) {
    return x * 2;
}

// main.toad
import("utils.toad");
var result = helper(5);  // 10
```

---

## 高级特性

### 成员调用分发

点号风格的方法调用在内部被转换：

```javascript
// 用户编写：
prices.sma(20)

// 内部转换为：
sma(prices, 20)
```

这适用于：
- **向量**：`v.sum()`、`v.avg()`、`v.push(x)`
- **字符串**：`s.upper()`、`s.trim()`、`s.substr(0, 5)`
- **映射**：`m.keys()`、`m.has(key)`、`m.delete(key)`
- **模块函数**：`prices.sma(20)` → `ta.sma(prices, 20)`

### 模板字符串

```javascript
var name = "Alice";
var age = 30;
var message = `你好，${name}！你今年 ${age} 岁。`;
```

### Mustache 模板渲染

当模板文本需要由 map/list/vector 数据驱动，而不是直接做表达式插值时，使用
`template_render(template, data [, partials])`。`mustache_render` 是它的别名。

```javascript
var data = map{
    name: "Ada",
    html: "<b>",
    items: list(map{name: "one"}, map{name: "two"})
};

var out = template_render(
    "Hi {{name}} {{html}} {{{html}}} {{#items}}{{name}};{{/items}}",
    data
);
// "Hi Ada &lt;b&gt; <b> one;two;"
```

map 支持点路径查找（`{{user.city}}`），list 和 vector 支持 section，缺失值输出为空。
第三个参数 `partials` 是 partial 模板 map，用于 `{{>name}}`，也支持
`{{>layout.item}}` 这样的点路径 partial 名。数据 map 中的函数值会作为 Mustache
lambda：接收原始 section 内容，返回的模板文本会在当前上下文中继续渲染。

---

## 错误处理

### Try-Catch

```javascript
try {
    var result = risky_operation();
    if (result < 0) {
        throw "不允许负数结果";
    }
} catch (error) {
    print("错误: " + error);
}
```

### 断言

```javascript
function divide(a, b) {
    assert(b != 0, "除数不能为零");
    return a / b;
}

divide(10, 0);  // 中止并显示消息："除数不能为零"
```

---

## 安全限制

默认 Script 上下文的递归限制为 100，节点和循环计数上限均为 `UINT32_MAX`。
直接初始化 Engine 环境时，默认递归限制为 100，节点限制为 100,000，
循环迭代限制为 10,000。长时运行的宿主应显式设置执行预算和中断回调。
上下文是公开 C API 中的不透明类型。

使用 `toad_script_set_interrupt` 设置协作中断，使用 `toad_script_set_memory_policy`
管理[保留内存](../advanced/memory-policy.md)。超出上下文预算后需重建上下文。
宿主和原生插件分配的外部内存可能超出这些统计的范围。

---

## 注释

```javascript
// 单行注释

/*
 * 多行注释
 * 可以跨越多行
 */

var x = 10;  // 行内注释
```

---

## 分号

分号在大多数情况下是**可选的**：

```javascript
// 带分号
var x = 10;
var y = 20;

// 不带分号（也有效）
var x = 10
var y = 20

// 块后面的分号是可选的
function test() {
    return 42;
}  // 不需要分号
```

---

## 最佳实践

### 1. 使用描述性名称

```javascript
// 好
var closing_prices = [100, 102, 104];
var moving_average = ta.sma(closing_prices, 20);

// 差
var x = [100, 102, 104];
var y = ta.sma(x, 20);
```

### 2. 优先使用点号风格以提高可读性

```javascript
// 好
var total = prices.sum();
var average = prices.avg();

// 也可以
var total = sum(prices);
var average = avg(prices);
```

### 3. 使用管道操作符进行链式操作

```javascript
// 好
var result = data
    |> filter(x > 0)
    |> map(x => x * 2)
    |> sum();

// 难以阅读
var result = sum(map(filter(data, x > 0), x => x * 2));
```

### 3.1 Java Stream 风格链式调用

`stream.*` 是 Toad 的语言 facade。可图化的数值型内存 pipeline
通过 **CMeta、CFlow 和 AST 回调** 执行；尚未进入 CFlow admission 的 source
形态或操作仍走现有 Toad / Engine eager adapter。

```javascript
var total = stream.of([1, -2, 3])
    .filter(x => x > 0)
    .map(x => x * 10)
    .reduce(0, (acc, x) => acc + x);

var values = list(1, 2, 3);
var doubled = stream.of(values)
    .map(x => x * 2)
    .toVector();

// 当前已验证的文件/文本路径：先 eager read，再 eager lines。
var line_count = stream.text(io.read_file("data.txt"))
    .lines()
    .count();
```

当前执行约束：

- core 当前直接注册的 factory 是 `stream.of(x)` 和
  `stream.text(text)`。
- 数值 vector literal、已绑定 vector，以及元素全部为 number/int64 的 list
  可以进入 CFlow 路径。
- 对已 admission 的数值 source，`filter`、`map`、numeric literal seed 的
  `reduce`、`count`、`collect`、`toList`、`toVector` 由 CFlow 执行。
- 捕获变量/有副作用 lambda、动态 reduce seed、异构 list、map/object stream
  以及有副作用的 `forEach` 仍走 legacy adapter。
- `stream.text(...).lines().count/collect/toList` 与
  `stream.text(...).split(sep).count/collect/toList` 现在都通过 typed
  synchronous CFlow Plan 执行，并保留 eager 文本求值语义。`collect/toList`
  会在 source 清理前把 borrowed CFlow slice 深拷贝成 Toad 自有字符串。
  `split` 保留空 separator 按 byte 切分以及首尾/连续空 token 的行为，source
  与 separator 表达式各只求值一次。
- 精确的 capture-free MAP `line => line.length()` 已通过显式 typed
  `LineSlice -> double` adapter 进入 CFlow，可用于
  `.lines().map(...).toVector/toList/collect`。
- 精确的 capture-free FILTER `line => line.length() > 0` 也已进入 CFlow，
  可用于 `.lines().filter(...).count/collect/toList`；其逻辑 callable 为
  `LineSlice -> bool`，但 FILTER 的 Graph 输出元素类型仍保持 `LineSlice`。
- 其它 string MAP/FILTER 形式，以及裸 `.lines()` / `.split(...)` stream，
  仍走 eager legacy adapter，也都不隐含 Reactive/backpressure 执行。
- 旧文档曾把 `stream.lines(path)`、`stream.csv(...)`、
  `stream.json(...)`、`stream.xml(...)` 列为 core factory；本次对当前
  core 的审计没有找到相应 factory 注册/测试，因此它们应视为后续
  migration/provider 设计输入，而不是已保证存在的 core API。
- provider-backed stream 可以在 provider 注册
  `stream.<source_kind>.<method>` 后走 provider member dispatch。

完整 source/operator/terminal ownership 与 Phase 2/3 规则见
**[stream.* → CFlow Migration Matrix](../stream-cflow-migration.md)**。

### 4. 显式处理错误

```javascript
// 好
try {
    var data = read_file("data.txt");
    process(data);
} catch (e) {
    print("读取文件失败: " + e);
}

// 有风险
var data = read_file("data.txt");  // 可能静默失败
```

---

## 下一步

- **[API 参考](api-reference.md)** - 完整函数参考
- **[插件开发](plugin-development.md)** - 使用 C/C++ 扩展 Toad
- **[模块文档](../modules/)** - 领域特定指南

---

**祝你编程愉快！**
