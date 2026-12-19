# Toad 闭包与生命周期

函数可以在声明它的作用域结束后继续读写捕获的变量。原生运行时执行 AST。
相同函数的不同调用有独立的局部变量，同一次调用里创建的闭包共享捕获的绑定。

## 共享状态

```javascript
function counter(start: number) {
    let n: number = start;
    return {next: () => ++n, read: () => n};
}
let left = counter(40);
let right = counter(0);
left.next();
left.next();
let answer = left.read();
let untouched = right.read();
```

`answer` 为 42，`untouched` 为 0。参数和局部变量的显式类型在捕获后仍然有效。
例如，接受动态输入的写入函数给 `n` 赋字符串会在赋值时抛错，旧值保持不变。

## 循环和遮蔽

```javascript
let readers = [];
for (let i = 0; i < 3; ++i) readers.push(() => i);
let digits = readers[0]() * 100 + readers[1]() * 10 + readers[2]();
```

这里 `digits` 为 12。循环每一轮有自己的 `let i`。改用 `var i` 会让三个函数
读到循环结束后的同一个值 3。`for...of` 中的 `let` 和 `const` 也按轮次绑定。
块中的词法声明从进入块时就遮蔽外层同名变量，在初始化前通过闭包读取会报错。

## 方法与箭头函数

```javascript
let meter = {
    n: 40,
    makeStep() { return () => ++this.n; },
    read() { return this.n; }
};
let step = meter.makeStep();
step();
step();
let answer = meter.read();
```

普通对象方法从调用位置取得 `this`，箭头函数捕获外层的 `this`。通过具名对象
直接调用方法时，方法可更新该绑定。临时对象按值传递。类实例具有引用身份。
在求值参数时重新绑定接收者，当前调用仍使用先前选中的接收者。

## 多次执行与回收

- 同一个 `toad_script_ctx_t` 保留顶层变量。再次执行同一段带有 `let` 声明的程序时，
  已发布的旧闭包仍引用上一轮的绑定。显式传入初始值可以避免依赖宿主已有的状态。
- 函数保存自己的参数和函数体语法。释放 `toad_script_compiled_t`、替换准备槽、
  淘汰缓存条目，都不会使已保存的函数失效。宿主必须等本次执行结束后才能释放执行计划。
- 引擎只提升实际捕获的变量。提升后的共享单元持有值和必要的类型信息，哈希表扩容
  不会改变单元地址。没有逃逸的普通参数在调用期间借用函数定义中的类型。
- 数组和对象可间接持有闭包。执行边界和长循环中的回收会保留仍能从外部到达的引用，
  并处理仅由快照、共享单元、实例和暂停生成器构成的循环。长期保存在全局集合中的
  回调仍然可达，需要由应用按业务生命周期移出集合。
- 需要执行生成器的 `finally` 时应显式关闭生成器或通过 `for...of` 提前退出。
  回收失去引用的生成器只释放存储，不运行脚本。

## 验证与测量

```powershell
slate test --preset tests --target test_script_ast
slate test --preset asan-tests --target test_script_ast
slate test --preset benchmarks --label benchmark --target bench_script_ast
```

[闭包回归](../script/test/test_script_ast.c)覆盖共享写入、词法遮蔽、循环捕获、
源码替换、调用帧内存和循环回收。`Closure Updates (1k calls)` 每次执行创建计数器，
调用一千次并校验总和 500500。比较相同构建、输入和执行入口的延迟与预热后保留字节。
这些数值不能替代进程峰值内存测量。参见[内存策略](advanced/memory-policy.md)
和[基准说明](../script/test/README.md)。
