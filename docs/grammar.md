
# Engine / Toad Language Grammar Reference

A TypeScript/JavaScript-like scripting language with a re2c lexer and a recursive-descent frontend that uses Pratt parsing for expressions.
**Toad** (`toad_script_ctx_t`) validates the parsed program and executes its AST. The browser WebAssembly target accepts a separate [numeric subset](../README.md#compile-numeric-toad-functions-for-browsers).

Toad is intentionally smaller than TypeScript/JavaScript. It focuses on host embedding, data binding, text processing, math/matrix computation, time-series analysis, technical indicators, and finance-oriented scripting.

---

## Table of Contents

1. [Module Architecture](#module-architecture)
2. [Syntax Overview](#syntax-overview)
3. [Data Types](#data-types)
4. [Operators](#operators)
5. [Variables & Assignment](#variables--assignment)
6. [Control Flow](#control-flow)
7. [Functions & Modules](#functions--modules)
8. [Object-Oriented Programming](#object-oriented-programming)
9. [Built-in Modules](#built-in-modules)
10. [Built-in Functions — Math & Statistics](#built-in-functions--math--statistics)
11. [Built-in Functions — Linear Algebra](#built-in-functions--linear-algebra)
12. [Built-in Functions — String](#built-in-functions--string)
13. [Built-in Functions — Vector](#built-in-functions--vector)
14. [Safety & Resource Limits](#safety--resource-limits)

---

## Module Architecture

Toad uses a unified registry for function dispatch. Functions can be:
1.  **Global Built-ins**: (e.g., `sin`, `cos`, `avg`, `sum`).
2.  **Environment Registered**: Native C functions registered via `toad_env_register_func`.
3.  **Module-based**: Functions grouped into modules (e.g., `json.query`, `csv.col`).
4.  **User Functions**: Defined in the script using the `function` keyword.

Lookup priority:
`Local Scope` → `Environment Functions` → `Module-based Functions` → `Global Registry`.

---

## Syntax Overview

- **Semicolons**: Optional at the end of statements.
- **Comments**:
  - `// Single line comment`
  - `/* Multi-line comment */`
- **Case Sensitivity**: Identifiers are case-sensitive.
- **Blocks**: Grouped by curly braces `{ ... }`.

`map` and `async` can be used as identifiers outside their contextual grammar
positions. `map{...}` introduces a map literal. The removed spellings
`struct{...}`, `nil`, `elif`, `<>`, and `func` produce syntax errors.

Template strings accept expressions inside `${...}`, including nested templates.
Interpolation syntax errors report the line and column in the original script.
A backslash before an interpolation marker keeps it as literal text, including the backslash.

---

## Data Types

1.  **Number**: 64-bit floating point (e.g., `3.14`, `-0.5`, `1e10`).
2.  **String**: UTF-8 string literal (`"hello"`) and template string (`` `hello` ``).
3.  **Int64**: 64-bit integer literal/runtime value (e.g., `42`).
4.  **Bool**: Native boolean (`true`, `false`).
5.  **Bytes**: Binary byte buffer returned by `bytes(s)`.
6.  **UUID**: 128-bit UUID value returned by `uuid(text)`, `uuid4()`, or `uuid7()`.
7.  **Datetime**: Parsed date-time value returned by `datetime(text)` or `datetime.parse(text)`.
8.  **Date**: Calendar date returned by `date.parse(text)`.
9.  **Time**: Time-of-day returned by `time.parse(text)`.
10. **Duration**: Millisecond duration returned by `duration.parse(text)`.
11. **Vector**: Array of numbers (e.g., `[1, 2, 3]`).
12. **Map**: Explicit script key-value container (e.g., `map{name: "Alice", age: 30}`).
13. **Object**: Host/parser plain record object with field access.
14. **List**: Heterogeneous array of any values (e.g., `list("hello", 42, [1,2])`).
15. **RegExp Object**: Regular expression object created with `RegExp("...")` or `/.../flags`.
16. **Null**: Absence of a value (`null`).

### Regular Expression Literals

Regex literals are syntax sugar for the existing core `RegExp` object API:

```js
let pattern = /\d{3}-\d{4}/;
let ok = pattern.test("555-1234");     // → 1
let pos = pattern.search("call 555-1234"); // → 5
let info = pattern.exec("call 555-1234");
let ci = /abc/i.test("ABC");           // → 1
```

`/pattern/flags` is lowered by the parser to `RegExp("pattern", "flags")`.
The literal shares the same runtime behavior and limitations as `RegExp(...)`;
the currently supported flag is `i` for case-insensitive matching. Escape a
literal slash inside the pattern as `\/`. Division expressions such as `10 / 2`
continue to parse as arithmetic division.

### Built-in Constants

| Name | Value | Description |
|---|---|---|
| `pi` | 3.14159265358979… | π |
| `e` | 2.71828182845904… | Euler's number |
| `inf` | ∞ | Positive infinity |
| `nan` | NaN | Not a Number |
| `true` | true | Boolean true |
| `false` | false | Boolean false |
| `null` | null | Null value |

### Type Introspection

| Function | Returns |
|----------|---------|
| `typeof(x)` | `"number"`, `"int64"`, `"bool"`, `"bytes"`, `"uuid"`, `"datetime"`, `"date"`, `"time"`, `"duration"`, `"string"`, `"vector"`, `"map"`, `"object"`, `"list"`, `"null"` |
| `is_number(x)` | `1.0` if number, else `0.0` |
| `is_int64(x)` | `1.0` if int64, else `0.0` |
| `is_bool(x)` | `1.0` if bool, else `0.0` |
| `is_bytes(x)` | `1.0` if bytes, else `0.0` |
| `is_uuid(x)` | `1.0` if UUID, else `0.0` |
| `is_datetime(x)` | `1.0` if datetime, else `0.0` |
| `is_date(x)` | `1.0` if date, else `0.0` |
| `is_time(x)` | `1.0` if time, else `0.0` |
| `is_duration(x)` | `1.0` if duration, else `0.0` |
| `is_string(x)` | `1.0` if string, else `0.0` |
| `is_vector(x)` | `1.0` if vector, else `0.0` |
| `is_map(x)` | `1.0` if map, else `0.0` |
| `is_object(x)` | `1.0` if plain object, else `0.0` |
| `is_list(x)` | `1.0` if list, else `0.0` |
| `is_null(x)` | `1.0` if null, else `0.0` |

```js
typeof(42)          // → "int64"
typeof(42.5)        // → "number"
typeof(true)        // → "bool"
typeof(bytes("Az")) // → "bytes"
typeof(uuid("01890f3e-5c5a-7cc2-9f2b-8b7f47f0c001")) // → "uuid"
typeof(datetime("Sat, 04 Mar 2006 13:27:54 GMT")) // → "datetime"
typeof(date.parse("2026-06-28")) // → "date"
typeof(time.parse("09:30:05"))   // → "time"
typeof(duration.parse("1h"))     // → "duration"
typeof("hello")     // → "string"
typeof([1,2,3])     // → "vector"
typeof(map{a: 1})   // → "map"
typeof(null)        // → "null"
is_number(42)       // → 1
is_string(42)       // → 0
is_uuid(uuid4())    // → 1
uuid_string(uuid7()) // → "019..."
datetime("Sat, 04 Mar 2006 13:27:54 GMT").year // → 2006
```

---

## Operators

| Type | Operators |
|------|-----------|
| Arithmetic | `+`, `-`, `*`, `/`, `%` (mod), `**` and `^` (power) |
| Comparison | `==`, `!=`, `===`, `!==`, `<`, `<=`, `>`, `>=` |
| Logic | `and`, `or`, `not`, `&&`, `\|\|`, `!` |
| Assignment | `=`, `+=`, `-=`, `*=`, `/=`, `%=`, `**=`, `^=`, `??=`, `&&=`, `\|\|=` |
| Update | Prefix or postfix `++` and `--` |
| Vector | `[]` (indexing), `[a..b]` (slicing) |
| Range | `..` (start..end) |
| Member | `.` (namespace or method access) |
| Optional Chaining | `?.name`, `?.[index]`, `?.(arguments)` |
| Nullish Coalescing | `??` (use RHS only when LHS is `null`; preserves the selected value) |
| Pipe | `\|>` (pipe LHS as first argument to RHS function) |
| Spread | `...` (spread elements) |
| Ternary | `? :` (conditional expression) |
| Arrow | `=>` (arrow function definition) |
| Checked expressions | `value as T`, `value satisfies T`, `literal as const` and postfix `value!` |

---


### Two layers of functions

| Layer | How registered | Examples |
|---|---|---|
| **Global registry** | `toad_module_t` sorted array — always available | `sin`, `sum`, `read_file`, `now`, `date`, `os_name` |
| **Toad plugins** | `import("name")` or `toad_script_load_plugin(ctx, "name")` | `ta.*`, `ts.*`, `http.*`, `strategy.*` |
---

## Variables & Assignment

`var` is function-scoped. `let` and `const` are block-scoped and cannot be
read or written before initialization. A constant needs an initializer.
A declaration list can mix simple bindings and patterns. Initializers execute
from left to right. All lexical names are reserved at block entry, including
later names in the same list. An export includes every declared name.
A traditional `for` permits expression lists in the initializer and update
positions, or a declaration list in the initializer. These commas do not
introduce a comma operator in ordinary expressions. The initializer and
each iteration have independent captured `let` bindings.

### Destructuring Assignment

```js
let [first, , third, ...tail] = [10, 20, 30, 40];
const {price: cost, fee = 2, ...info} = {price: 40, symbol: "ABC"};
let total = cost + fee;
```

Patterns can nest. Defaults apply to absent entries. An explicit `null`
counts as present. Ordinary assignments validate the targets before
committing staged writes.

### Types and functions

```js
interface Point { x: number; y?: number }
type Pair<T> = [T, T];
function add(p: Point): number { return p.x + (p.y ?? 0); }
let pair: Pair<number> = [40, 2];
let answer: number = add({x: pair[0], y: pair[1]});
```

Use `type`, `interface`, unions, literal tags, callable types, arrays, tuples
and generic constraints to describe values. The checker uses assignments,
branch guards and reachable exits to narrow unions. Unknown inputs cross
explicit type contracts at runtime. See [type checking](language-guide.md#type-annotations-and-inference).

### Type expressions and enums

```js
interface Cell<T> { readonly value: T }
interface Line extends Cell<number> { fee?: number }
enum Stage { Start = 40, Middle, Done }
type Patch<T> = Partial<T>;
let line: Line = {value: Stage.Start};
let change: Patch<Line> = {fee: 2};
let field: keyof Line = "value";
let total: Line["value"] = line.value + (change.fee ?? 0);
let state: Stage.Done = total as Stage.Done;
```

- `T[]`, `Array<T>`, `readonly T[]`, `ReadonlyArray<T>` and
  `readonly [A, B]` describe sequences. `T[number]` selects an element
  type. `T[0]` selects a specific tuple position. Tuple labels are optional.
  Optional positions follow required ones, as in `[id: number, tag?: string]`.
  Reading an absent optional position gives `null`.
  A trailing rest array permits more elements after the fixed prefix,
  as in `[tag: string, ...values: int64[]]`.
- `keyof T`, `typeof binding` in a type and `T["key"]` select the keys,
  binding type and property type respectively. The record utilities are
  `Partial`, `Required`, `Pick`, `Omit`, `Readonly` and `Record`.
- `&` binds more tightly than `|`. A conditional type
  `T extends U ? X : Y` binds after both. Parentheses group a type.
  The test can capture types, as in `T extends Array<infer U> ? U : never`.
  `U` is local to the true branch. `infer U extends V` adds a constraint.
  `Exclude`, `Extract`, `NonNullable` and `Awaited` act on union members.
  Conditional, mapped and utility types in a generic signature may depend
  on the call's type arguments. Sequence callbacks infer their arguments
  from the input types. See [generic callbacks](language-guide.md#generic-callbacks-and-conditional-results).
- Mapped types use string keys, as in `{[K in keyof T]: T[K]}`. They accept
  `readonly` and `?` modifiers with optional `+` or `-` prefixes.
  An `as` clause can rename, duplicate or filter a key, for example
  `{[K in keyof T as Exclude<K, "tag">]: T[K]}`.
  `{[key: string]: V}` denotes an open dictionary.
- In a generic function `K extends keyof T` constrains a key. `T[K]`
  selects its result type. Template literal types support primitive slots,
  literal unions and `infer` captures. The four case operators are
  `Uppercase`, `Lowercase`, `Capitalize` and `Uncapitalize`.
  See [template literal types and generic keys](language-guide.md#template-literal-types-and-generic-keys).
- A generic callable type can be written as `<T>(x: T) => T`. Record,
  interface and abstract method signatures use `id<T>(x: T): T`.
  Callable types support optional parameters and a final rest array.
  `Parameters<F>` and `ReturnType<F>` inspect known callables.
  Generic parameters with defaults follow all required type parameters.
  See [type operators](language-guide.md#intersections-conditional-types-and-mapped-records).
- In a return position, `parameter is Type` declares a checked boolean
  predicate. It must refer to a named parameter other than a rest argument.
  See [type predicates](language-guide.md#type-predicates).
- Array patterns accept vectors, lists, strings, sets, typed arrays and
  synchronous generators. Skips consume one element. A final `...name`
  collects the remaining elements. Both `[]` and `{}` are valid patterns.
  See [destructuring](language-guide.md#destructuring-assignment).
- Enum members accept integer and string literals or an earlier member.
  Ordinary integer members generate a reverse mapping. A `const enum`
  is scoped to its block and permits only direct literal member reads. See
  [examples and restrictions](language-guide.md#enums).
- `declare const name: Type, other: Type;` describes existing inputs.
  Each [declared value](language-guide.md#declaring-host-values) is read
  in the executing context. The declaration cannot initialize or replace it.
- A block may contain `declare function name(parameters): Result;`.
  The [ambient signature](language-guide.md#declaring-host-functions)
  applies to direct calls and creates no runtime implementation.
- Synchronous functions can use `asserts x` or `asserts x is T` to
  narrow after a successful call. See [assertion functions](language-guide.md#assertion-functions).
- Type expansion is limited to 96 nested levels and 65,536 type nodes
  in each of the resolution and durable copy budgets for a validation pass.
- [Recursive data types](language-guide.md#recursive-data-types) require a
  record, array, tuple or dictionary boundary and unchanged arguments.
  A finite type graph keeps a back reference to the enclosing shape.
  Expanding a fixed number of copies would either truncate a field check or
  reject valid deeper inputs. Copying rebuilds the links in the destination
  arena. Worker keys encode ancestor distances. Host and Worker accounting
  charge each owned path and stop at its back reference. Runtime checks
  independently bound nesting and recursive visits. The representation is
  internal. Rolling back requires rejecting recursive uses during resolution
  before reverting the graph-aware traversals.

### Function Definition (`=` with call LHS)

When the left side of `=` is a call-expression with identifier arguments, it defines a function:

```
f(x)    = x * 2;          // single parameter
area(w, h) = w * h;       // multiple parameters
```

---

### Generators and iteration

`function*` creates a synchronous iterator with `next`, `throw` and `return`.
Use `yield` as a statement or inside an expression, for example
`return 40 + (yield 1)`. Loop conditions, computed write keys and `case`
labels may also suspend. A missing item or field may suspend in a
destructuring default. Function parameters cannot suspend. `yield*` delegates to
an iterable. `for...of` visits values, including complete UTF-8 characters,
and closes an unfinished generator on early exit. See the
[generator examples](language-guide.md#synchronous-generators).

`async function*` creates an `AsyncGenerator<Yield, Return, Next>`.
A resume returns a handle for one iterator result. `for await (const x of source)`
awaits each step and closes the iterator on early exit. Only `of` is valid in
this form. Async generators may delegate to synchronous or async sources.
Class and object methods accept `*name()`, `async name()` and `async *name()`.
See [async generators](language-guide.md#async-generators).

## Async functions and await

`async function` supports named declarations and anonymous
function expressions in scheduler-enabled Script contexts. A call binds its
arguments using ordinary function rules, submits the body to the context's
Task executor, and returns an `AsyncHandle`. The body runs cooperatively on
the executor shard.

```javascript
async function calculate(x) {
    await task.sleep(5);
    return x * 2;
}

work = calculate(21);
answer = await work;  // 42
```

At the script entry point, `await` waits while allowing the executor to run.
Inside a task, `await` suspends the current coroutine when necessary. Awaiting
an `AsyncHandle` consumes it and delivers its result or throws the task's
exception in the waiting scope. Use `task.cancel(handle)` to request
cancellation and `task.release(handle)` to discard a completed result.
`new Promise<T>(executor)` invokes the executor immediately with resolve
and reject callbacks. The first settlement wins. A supplied handle is
consumed on resolution. The constructor accepts zero to two required
callback parameters, and a generator cannot serve as an executor.
See [Promise operations](language-guide.md#async-functions-and-promise-operations)
for contextual typing and [task ownership](advanced/tasks.md) for quotas.
`Promise.resolve`, `reject`, `all`, `allSettled`, `any` and `race` use the same
single-consumer tasks. Chaining `then`, `catch` or `finally` returns a new handle.
`then<Ok, Recovery>` and `catch<Recovery>` check the selected callback's
eventual result. Omit either the second type in `then` or all type arguments
for inference. On fulfillment, a missing or `null` handler forwards the
input and still checks an explicit `Ok`. A missing rejection handler
propagates the original rejection. Explicit types require positional
callbacks. `finally` takes no type arguments.

Each unconsumed handle occupies a Task registry slot. Admission fails when
the registry or executor queue reaches capacity.

`await` also accepts a [WorkerHandle](advanced/workers.md). Ordinary values,
including maps, pass through by value. Legacy maps with `status` and `value`
fields can be read explicitly with `packet.value`.

## Control Flow

### If / Else
```js
if (a > b) {
    print("a is greater");
} else if (a == b) {
    print("equals");
} else {
    print("b is greater");
}
```

### Ternary Operator
```js
label = x > 0 ? "positive" : "negative";
```

### While / For Loops
```js
var i = 0;
while (i < 10) {
    i += 1;
    if (i == 5) continue;
    if (i == 8) break;
}

for (var i = 0; i < 10; i += 1) { print(i); }

for (x in [10, 20, 30]) { print(x); }
```

An identifier followed by `:` can label a `for`, `while`, `do...while` or
`switch` statement. Multiple labels may precede one statement. A same-line
`break name` exits the target. A same-line `continue name` starts its next
iteration and requires a loop. Unknown, duplicate active and cross-function
labels are errors. Numeric Wasm compilation rejects labelled jumps.

### Switch Statement
```js
switch (status) {
    case 1:  print("Active");
    case 2:  print("Pending");
    default: print("Unknown");
}
```

### Error Handling (try / catch / throw)

Structured error recovery for graceful failure handling.

```js
try {
    if (b == 0) throw "division by zero";
} catch (e) {
    print("Error: " + e);
}
```

---

## Functions & Modules

### User Defined Functions
Functions are defined using the `function` keyword. They support recursion and local scoping.

```js
function fib(n) {
    if (n <= 1) return n;
    return fib(n-1) + fib(n-2);
}
```

### Anonymous Functions and Arrow Functions (Lambdas)

Toad supports modern anonymous functions and arrow expressions, which are essentially **Lambda expressions**, ideal for passing logic as variables or callbacks.

```js
// Anonymous function (lambda)
var square = function(x) { return x * x; };

// Arrow functions (lambdas)
var log_prefix = (msg) => "[INFO] " + msg;
var cube = (x) => x * x * x;
var data = () => map{id: 1};

// Calling a bound arrow function
var emit = (x) => print(x);
emit(100);
```

### Default Arguments

Parameters can have default values using `=`. Defaults are evaluated when the argument is omitted.

```js
function greet(name = "world") {
    return "hello " + name;
}
greet()         // → "hello world"
greet("Alice")  // → "hello Alice"
```

### Optional Chaining (`?.`)

Safe member access that returns `null` instead of error when the object is null.

```js
user = map{name: "Alice", address: map{city: "NYC"}};
city = user?.address?.city;  // → "NYC"
```

### Pipe Operator (`|>`)

Pipes the left-hand value as the first argument to the right-hand function call.

```js
// Equivalent to: ta.rsi(ta.sma(prices, 14), 14)
prices |> ta.sma(14) |> ta.rsi(14);
```

### Import
Load and execute external script files. Named, renamed, default and namespace
imports of script exports are supported. Imported values are snapshots.
See [module examples](language-guide.md#named-and-default-imports).
```js
import("utils.toad");
```

---

## Object-Oriented Programming

Class and interface declarations are statement-level declarations; do not prefix them with `var` or `let`.

```js
class Counter {
    private value = 0;
    protected static seed = 10;

    constructor(start) { this.value = start; }
    add(delta) { this.value = this.value + delta; return this.value; }
    static base() { return Counter.seed; }
}

interface Shape {
    area();
}
```

Class body members:

| Form | Meaning |
|---|---|
| `name;` | Public instance field initialized to `null` |
| `name = expr;` | Public instance field with a default value |
| `readonly name: T;` | Field initialized through `this` in the declaring constructor |
| `class Cell<T extends number> { ... }` | Generic class with a constraint on the instance type |
| `class Rows<U> extends Cell<U[]> { ... }` | Pass an array type to an unconstrained generic base |
| `map<U>(f: (x: T) => U): Cell<U> { ... }` | Concrete method with its own type parameter |
| `constructor(public x: T, private y: U) { ... }` | Parameter properties initialized after a leading `super(...)` call |
| `method(x: T, y?: U): R { ... }` | Method with a typed result and optional parameter |
| `static name = expr;` | Static field on the class value |
| `get name(): T { ... }` | Computed property with no parameters and a required result |
| `set name(value: T) { ... }` | Setter with one required parameter and no result value |
| `get name(): T;` / `set name(value: T);` | Interface or abstract property signatures |
| `public name = expr;` | Explicit public field |
| `protected name = expr;` | Field visible to the declaring class and subclasses |
| `private name = expr;` | Field visible only to the declaring class |
| `method(args) { ... }` | Instance method |
| `static method(args) { ... }` | Static method |
| `abstract method(args);` | Abstract method requirement |
| `static method(args);` | Static interface method requirement |

Access modifiers may be used with methods and fields. Dynamic `_name` private members are still recognized for compatibility, but explicit `private` / `protected` declarations are preferred for new code.

Core OOP expressions:

| Form | Meaning |
|---|---|
| `Class(args)` / `new Class(args)` | Construct an instance |
| `new Cell<number>(42)` / `new Cell(42)` | Specify or infer instance type arguments |
| `value.map<string>(format)` | Select the type argument for a generic method |
| `obj.field` / `obj.method(args)` | Instance member access / call |
| `Class.field` / `Class.method(args)` | Static member access / call |
| `super(args)` | Parent constructor call |
| `super.method(args)` / `super.field` | Parent member access from a subclass method |
| `value instanceof ClassOrInterface` | Runtime class or interface identity check |

Methods may overload arity, scalar types and nominal class or interface
identities. Exact integer and boolean tags take precedence. The AST evaluator
uses shared call frames for instance, static and parent calls. A class can
implement multiple interfaces. A structural instance check considers public
fields, accessors and methods, including inherited members. Checking an
interface does not run a getter. Plain assignment only calls the setter.
Compound updates invoke a getter once before evaluating the right side.
See [computed properties](language-guide.md#computed-properties).

---

## Built-in Modules

### IO Module — File Operations (global)
All IO functions are registered globally via `toad_module_io()`. No `import` or namespace prefix needed.

| Script function | Behaviour |
|---|---|
| `read_file(path)` | Read file contents as string (or 0 on failure) |
| `write_file(path, content)` | Write string to file → 0 on success |
| `append_file(path, content)` | Append string to file → 0 on success |
| `copy_file(src, dst)` | Copy file contents → 0 on success |
| `file_exists(path)` | 1.0 if path exists, else 0.0 |
| `file_size(path)` | Size in bytes (or -1 on failure) |
| `file_stat(path)` | Vector `[size, mtime_s, is_file, is_dir]` (or 0) |
| `file_truncate(path, length)` | Truncate or extend a file → 0 on success |
| `is_file(path)` | 1.0 if regular file, else 0.0 |
| `is_dir(path)` | 1.0 if directory, else 0.0 |
| `file_remove(path)` | Delete file → 0 on success |
| `file_rename(old, new)` | Rename/move file → 0 on success |

### IO Module — Directory Operations (global)

| Script function | Behaviour |
|---|---|
| `listdir(path)` | Directory entry names as a list of strings |
| `glob(pattern)` | Matching paths as a list of strings |
| `mkdir(path [, mode])` | Create directory → 0 on success |
| `mkdir_recursive(path [, mode])` | Create directory and missing parents → 0 on success |
| `rmdir(path)` | Remove directory → 0 on success |
| `rmdir_recursive(path)` | Remove directory tree → 0 on success |
| `tmpdir()` | Returns temporary directory path string |

### IO Module — Path Utilities (global)

| Script function | Behaviour |
|---|---|
| `path_join(base, rel)` | Join path components → string |
| `path_dirname(path)` | Directory component → string |
| `path_basename(path)` | Filename component → string |
| `path_is_absolute(path)` | 1.0 if absolute path, else 0.0 |

### IO Module — Date / Time (global)

| Script function | Behaviour |
|---|---|
| `now()` | Current Unix timestamp (seconds) |
| `date(str)` | Parse date string with Salts datetime parser → Unix timestamp |
| `date_utc(str)` | Parse fixed UTC date/time text → Unix timestamp |
| `format_date(ts [, fmt])` | Format timestamp → string (default RFC 822; custom format uses host local time) |
| `format_date_utc(ts [, fmt])` | Format timestamp in UTC → string |

The core runtime and parser module expose native datetime functions:
`datetime(text)`, `datetime.parse(text)`, `datetime.to_time(value)`,
`datetime.timestamp(value)`, and `datetime.format_rfc822(timestamp)`.
Datetime values support field access such as `year`, `month`, `day`, `hour`,
`minute`, `second`, `tz_offset`, `has_tz`, `day_of_week`, and `timestamp`.
Native date/time/duration values are exposed through `date.parse(text)`,
`time.parse(text)`, and `duration.parse(text)`. `date` supports `year`,
`month`, and `day`; `time` supports `hour`, `minute`, `second`, and
`millisecond`; `duration` supports `milliseconds`/`ms` and `seconds`.

### IO Module — Platform Info (global)

| Script function | Behaviour |
|---|---|
| `os_name()` | Returns `"windows"`, `"linux"`, `"macos"`, or `"unknown"` |
| `pid()` | Current process ID |
| `uptime_ms()` | Milliseconds since process start |
| `monotonic_ms()` | Monotonic clock in milliseconds |

---

### Vector Arithmetic

Vector operations are **element-wise**. Scalar broadcasting is supported.

```
[1, 2, 3] + [4, 5, 6]  // → [5, 7, 9]
[1, 2, 3] * 10          // → [10, 20, 30]
[10, 20] - [3, 4]       // → [7, 16]
```

### Indexing & Slicing

```
v = [10, 20, 30, 40, 50];
v[0]       // → 10.0  (0-based)
v[1..4]    // → [20, 30, 40]  (exclusive end)

s = "hello";
s[1..4]    // → "ell"
```

---

## Assignment details

The language uses standard assignment.

| Token | Lexeme | Valid context |
|-------|--------|---------------|
| `ASSIGN` | `=` | Variable assignment OR function definition |
| `VAR / LET / CONST` | `var / let / const` | Function-scoped or lexical declarations |
| `EQ` | `==` | Equality comparison (never assignment) |

### Basic Assignment (`=`)

The primary assignment operator. Works for both variables and function definitions.

```js
x = 42;
name = "Alice";
prices = [100, 102, 104];
```

### `var` and `let` keywords

Assignment updates the nearest binding. An undeclared name creates a function-local or script binding. Use `let` for block scope.

```js
var x = 10;
let msg = "hi";
x = 20; // Re-assignment without keyword
```

### Semicolons

Semicolons are used as statement separators. However, they are **optional** after any block-expression (like `if`, `while`, `function`).

```js
function f(x) {
    return x * 2;
} // No semicolon needed here

f(10) // No semicolon needed for the last statement in a script
```

### Function Definition (`=` with call LHS)

When the left side of `=` is a call-expression with identifier arguments, it defines a function:

```
f(x)    = x * 2;          // single parameter
area(w, h) = w * h;       // multiple parameters
```

The grammar dispatches on the left node type at parse time:

- `VARIABLE = expr` → assignment
- `VARIABLE(VARIABLE, ...) = expr` → function definition

### Compound Assignment

```
x = 10;
x += 5;   // x = 15  (sugar for x = x + 5)
x -= 3;   // x = 12
x *= 2;   // x = 24
x /= 4;   // x = 6
```

### Comparison: `==` vs `=`

```
x = 10;    // assigns 10 to x
x == 10;    // evaluates to 1.0 (true), does NOT assign
```

### Alternative logical operators

The lexer accepts both word and symbolic forms — they are identical tokens:

| Word form | Symbolic form |
|-----------|---------------|
| `and`     | `&&`          |
| `or`      | `\|\|`        |
| `not`     | `!`           |

```
1 and 0   // ≡  1 && 0  → 0
1 or 0    // ≡  1 || 0  → 1
not 0     // ≡  !0      → 1
```

### Variable Persistence

Top-level bindings persist across calls on the same `toad_script_ctx_t`. Redeclaring a lexical name on another run starts a new binding for that run. Existing closures retain the old one.

```c
toad_script_run(ctx, "x = 100;");
toad_script_run(ctx, "y = x + 50;");  // y = 150 ✓
```

---

## Control Flow

### `if` / `else`

```
if (condition) { ... } else { ... }
if (condition) { ... }              // else is optional
```

```
x = if (score > 80) { "A" } else { "B" };
```

---

## Built-in Functions — Math & Statistics

| Function                                    | Returns  | Description                              |
|---------------------------------------------|----------|------------------------------------------|
| `clamp(x, lo, hi)`                          | number   | Clamp x into [lo, hi]                    |
| `saturate(x)`                               | number   | Clamp x into [0, 1]                      |
| `step(edge, x)`                             | number   | 0 if x < edge, else 1                    |
| `lerp(a, b, t)`                             | number   | Linear interpolation                     |
| `inverse_lerp(a, b, x)`                     | number   | Solve t where x = lerp(a, b, t)          |
| `remap(x, in0, in1, out0, out1)`            | number   | Map range [in0,in1] to [out0,out1]       |
| `smoothstep(edge0, edge1, x)`               | number   | Hermite-smoothed interpolation           |
| `radians(deg)` / `degrees(rad)`             | number   | Angle conversion                         |
| `fract(x)`                                  | number   | Fractional part                          |
| `cbrt(x)`                                   | number   | Cube root                                |
| `hypot(x, y)`                               | number   | Stable `sqrt(x*x + y*y)`                 |
| `log1p(x)` / `expm1(x)`                     | number   | Accurate near zero                       |
| `exp2(x)`                                   | number   | 2^x                                      |
| `logn(x, base)`                             | number   | Logarithm with arbitrary base            |
| `copysign(x, y)`                            | number   | Magnitude of x with sign of y            |
| `is_nan(x)` / `is_inf(x)`                   | number   | Predicate (1.0 true, 0.0 false)          |
| `relu(x)` / `sigmoid(x)` / `softplus(x)`    | number   | Common ML activation functions           |
| `fibonacci(n)`                              | number   | n-th Fibonacci number                    |
| `gcd(a, b)`                                 | number   | Greatest common divisor                  |
| `normal_rand(mu, sigma)`                    | number   | Sample from N(μ, σ²)                    |
| `median(v)`                                 | number   | Median of vector                         |
| `percentile(v, p)`                          | number   | p-th percentile (0–100)                  |
| `geometric_mean(v)`                         | number   | Geometric mean                           |
| `harmonic_mean(v)`                          | number   | Harmonic mean                            |
| `skewness(v)`                               | number   | Sample skewness                          |
| `kurtosis(v)`                               | number   | Sample excess kurtosis                   |
| `stats.normal_pdf(x[, mu, sigma])`          | number   | Normal probability density               |
| `stats.normal_cdf(x[, mu, sigma])`          | number   | Normal cumulative distribution           |
| `stats.normal_quantile(p[, mu, sigma])`     | number   | Inverse normal CDF                       |
| `stats.t_pdf(x, df)`                        | number   | Student t probability density            |
| `stats.t_cdf(x, df)`                        | number   | Student t cumulative distribution        |
| `stats.t_quantile(p, df)`                   | number   | Inverse Student t CDF                    |
| `stats.t_test_1samp(v, mean)`               | map      | One-sample t-test result: `t`, `df`, `p` |

---

## Built-in Functions — Linear Algebra

Matrices are stored **column-major** in flat vectors, matching the `miniblas/linalg`
backend used by core matrix operations.
`miniblas/linalg` backed functions accept an optional final layout flag:
omit it or pass `0` for column-major storage, or pass `1` for Eigen-style
row-major storage.

| Function                                    | Returns  | Description                              |
|---------------------------------------------|----------|------------------------------------------|
| `det2(m)`                                   | number   | Determinant of 2×2 matrix               |
| `det3(m)`                                   | number   | Determinant of 3×3 matrix               |
| `inv2(m)`                                   | vector   | Inverse of 2×2 matrix (4 elements)      |
| `inv3(m)`                                   | vector   | Inverse of 3×3 matrix (9 elements)      |
| `matrix.add(A, B, rows, cols[, layout])`    | vector   | Elementwise matrix addition             |
| `matrix.sub(A, B, rows, cols[, layout])`    | vector   | Elementwise matrix subtraction          |
| `matrix.hadamard(A, B, rows, cols[, layout])` / `matrix.mul(...)` | vector | Elementwise matrix product |
| `matrix.scale(A, rows, cols, scalar[, layout])` | vector | Scale every matrix element              |
| `matmul(A, B, m, k, n[, layout])`           | vector   | Matrix multiply: (m×k) × (k×n)          |
| `matrix.copy(A, rows, cols[, layout])`      | vector   | Copy a flat matrix vector               |
| `matrix.flatten(A, rows, cols[, layout])`   | vector   | Return a flat matrix copy               |
| `matrix.reshape(A, old_rows, old_cols, new_rows, new_cols[, layout])` | vector | Validate shape-compatible reshape |
| `matrix.slice(A, rows, cols, row0, row_count, col0, col_count[, layout])` | vector | Extract a matrix block |
| `matrix.identity(n[, layout])`              | vector   | Create an n×n identity matrix           |
| `matrix.eye_like(A, rows, cols[, layout])`  | vector   | Create an identity-shaped matrix        |
| `matrix.dot(a, b)`                          | number   | Vector dot product                      |
| `matrix.outer(a, b[, layout])`              | vector   | Vector outer product                    |
| `matrix.add_row(A, row, rows, cols[, layout])` | vector | Broadcast-add a row vector              |
| `matrix.sub_row(A, row, rows, cols[, layout])` | vector | Broadcast-subtract a row vector         |
| `matrix.mul_row(A, row, rows, cols[, layout])` | vector | Broadcast-multiply a row vector         |
| `matrix.div_row(A, row, rows, cols[, layout])` | vector | Broadcast-divide by a row vector        |
| `matrix.add_col(A, col, rows, cols[, layout])` | vector | Broadcast-add a column vector           |
| `matrix.sub_col(A, col, rows, cols[, layout])` | vector | Broadcast-subtract a column vector      |
| `matrix.mul_col(A, col, rows, cols[, layout])` | vector | Broadcast-multiply a column vector      |
| `matrix.div_col(A, col, rows, cols[, layout])` | vector | Broadcast-divide by a column vector     |
| `matrix.sum(A, rows, cols[, axis][, layout])` | number/vector | Sum all elements, or reduce by axis |
| `matrix.mean(A, rows, cols[, axis][, layout])` | number/vector | Mean of all elements, or reduce by axis |
| `matrix.min(A, rows, cols[, axis][, layout])` | number/vector | Minimum of all elements, or reduce by axis |
| `matrix.max(A, rows, cols[, axis][, layout])` | number/vector | Maximum of all elements, or reduce by axis |
| `matrix.variance(A, rows, cols[, axis][, layout])` / `matrix.var(...)` | number/vector | Population variance |
| `matrix.std(A, rows, cols[, axis][, layout])` | number/vector | Population standard deviation |
| `matrix.argmin(A, rows, cols[, axis][, layout])` | number/vector | Index of minimum value |
| `matrix.argmax(A, rows, cols[, axis][, layout])` | number/vector | Index of maximum value |
| `matrix.row(A, rows, cols, index[, layout])` | vector | Extract one row                         |
| `matrix.col(A, rows, cols, index[, layout])` | vector | Extract one column                      |
| `matrix.det(A, n[, layout])`                | number   | Generic n×n determinant                 |
| `matrix.diag(A, rows, cols[, layout])`      | vector   | Extract the main diagonal               |
| `matrix.zeros(rows, cols[, layout])`        | vector   | Create a dense zero matrix              |
| `matrix.ones(rows, cols[, layout])`         | vector   | Create a dense matrix filled with `1`   |
| `matrix.full(rows, cols, value[, layout])`  | vector   | Create a dense matrix filled with value |
| `matrix.inv(A, n[, layout])`                | vector   | Generic n×n inverse                     |
| `matrix.norm(A, rows, cols[, kind][, layout])` | number | Matrix norm: Frobenius, `"l1"`, `"inf"` |
| `matrix.rank(A, rows, cols[, tol][, layout])` | number | Numerical matrix rank                   |
| `matrix.cond(A, rows, cols[, layout])`      | number   | 2-norm condition estimate               |
| `matrix.slogdet(A, n[, layout])`            | vector   | `[sign, log(abs(det))]` through LU      |
| `matrix.solve(A, B, n, cols[, layout])`     | vector   | Solve `A * X = B`                       |
| `matrix.shape(A, rows, cols[, layout])`     | vector   | Validate and return `[rows, cols]`      |
| `matrix.info(A, rows, cols[, layout])`      | map      | Matrix metadata                         |
| `matrix.rows(A, rows, cols[, layout])`      | number   | Validate and return row count           |
| `matrix.cols(A, rows, cols[, layout])`      | number   | Validate and return column count        |
| `matrix.trace(A, rows, cols[, layout])`     | number   | Sum the main diagonal                   |
| `matrix.transpose(A, rows, cols[, layout])` | vector   | Transpose preserving declared layout    |
| `transpose(m, rows, cols)`                  | vector   | Transpose matrix                         |
| `eig2(m)`                                   | vector   | Eigenvalues of 2×2 matrix               |
| `eig3(m, out)`                              | number   | Eigenvalues of 3×3 into out vector      |
| `trace2(m)`                                 | number   | Trace of 2×2 matrix                     |
| `linalg.qr(A, rows, cols[, layout])`        | list     | `[Q, R]` QR decomposition               |
| `linalg.lu(A, n[, layout])`                 | list     | `[L, U, pivots]` LU decomposition       |
| `linalg.lu_solve(A, B, n, cols[, layout])`  | vector   | Solve linear systems through LU         |
| `linalg.solve_cholesky(A, B, n, cols[, layout])` | vector | Solve SPD systems through Cholesky |
| `linalg.det_lu(A, n[, layout])`             | number   | Determinant through LU                  |
| `linalg.rank(A, rows, cols[, tol][, layout])` | number | Alias for `matrix.rank`                 |
| `linalg.cond(A, rows, cols[, layout])`      | number   | Alias for `matrix.cond`                 |
| `linalg.eigh(A, n[, layout])`               | vector   | Symmetric eigenvalues, ascending        |
| `linalg.pinv(A, rows, cols[, layout])`      | vector   | Pseudoinverse for square or tall full-rank matrices |
| `linalg.lstsq(A, b, rows, cols[, layout])`  | vector   | Least-squares solution                  |
| `linalg.svd(A, rows, cols[, layout])` / `linalg.svd2(...)` | vector | Singular values sorted descending |
| `linalg.eig2(A)`                            | vector   | 2×2 eigenvalues alias                   |

Most `matrix.*` helpers also have global `mat_*` aliases, including
`mat_copy`, `mat_flatten`, `mat_reshape`, `mat_slice`, `mat_dot`, `mat_outer`,
`mat_identity`, `mat_eye_like`, `mat_var`, `mat_std`, `mat_argmin`, `mat_argmax`,
and the existing arithmetic/reduction aliases.
For `matrix.norm(A, rows, cols, x)`, a numeric `x` is interpreted as the layout flag;
use string kinds such as `"l1"` or `"inf"` when passing four arguments.
For matrix reductions, the fourth argument is always the axis; pass layout as the fifth
argument: `matrix.sum(A, rows, cols, 0, 1)`.
Prefer `matrix.variance(...)` or `mat_var(...)` in source text because `var` is
also a declaration keyword.

```
det2([1, 2, 3, 4])   // column-major [1 3; 2 4], 1*4 - 3*2 = -2

// [1 3; 2 4] * [5 7; 6 8]
matmul([1, 2, 3, 4], [5, 6, 7, 8], 2, 2, 2)
// → [23, 34, 31, 46]

// Explicit row-major input/output, like Eigen::RowMajor
matmul([1, 2, 3, 4], [5, 6, 7, 8], 2, 2, 2, 1)
// → [19, 22, 43, 50]

matrix.hadamard([1, 2, 3, 4], [10, 20, 30, 40], 2, 2)
// → [10, 40, 90, 160]

matrix.sum([1, 4, 2, 5, 3, 6], 2, 3, "col")
// → [5, 7, 9]

matrix.row([1, 2, 3, 4, 5, 6], 2, 3, 1, 1)
// → [4, 5, 6]

matrix.info([1, 2, 3, 4], 2, 2).order
// → "col"

matrix.full(2, 3, 7)
// → [7, 7, 7, 7, 7, 7]

matrix.det([1, 0, 5, 2, 1, 6, 3, 4, 0], 3)
// → 1

matrix.norm([1, -4, -2, 5, 3, -6], 2, 3, "l1")
// → 9

matrix.diag([1, 3, 5, 2, 4, 6], 3, 2)
// → [1, 4]

matrix.trace([1, 3, 5, 2, 4, 6], 3, 2)
// → 5

matrix.transpose([1, 2, 3, 4, 5, 6], 2, 3, 1)
// → [1, 4, 2, 5, 3, 6]

matrix.solve([2, 1, 1, 3], [5, 10], 2, 1)
// → [1, 3]

linalg.lu([4, 2, 2, 3], 2)
// → [L, U, pivots]

matrix.rank([1, 2, 2, 4], 2, 2)
// → 1

linalg.eigh([2, 1, 1, 2], 2)
// → [1, 3]

linalg.svd([1, 0, 0, 0, 2, 0], 3, 2)
// → [2, 1]

matrix.slice([1, 2, 3, 4, 5, 6], 2, 3, 0, 2, 1, 2)
linalg.svd([3, 0, 0, 4], 2, 2)
stats.t_test_1samp([1, 2, 3, 4], 2.5).df
```

---

## Built-in Functions — Table

Table helpers operate on `list(map{...})` values.

| Function                                    | Returns  | Description                              |
|---------------------------------------------|----------|------------------------------------------|
| `table.select(rows, field...)`              | list     | Project selected fields from each row    |
| `table.filter(rows, predicate)`             | list     | Keep rows accepted by a script function or function name |
| `table.groupby(rows, key, value[, op])`     | map      | Aggregate by key; `op` is `"sum"`, `"mean"`, or `"count"` |
| `table.join(left, right, key)`              | list     | Inner join two row lists by key          |

```
var rows = list(map{id:1, group:"a", value:10}, map{id:2, group:"a", value:20});
var grouped = table.groupby(rows, "group", "value", "mean");
grouped.a.value  // → 15
```

---

## Built-in Functions — String

| Function                          | Returns  | Description                                    |
|-----------------------------------|----------|------------------------------------------------|
| `"a" + "b"`                       | string   | Concatenation                                  |
| `len(s)`                          | number   | String length in bytes                         |
| `lower(s)`                        | string   | Lowercase                                      |
| `upper(s)`                        | string   | Uppercase                                      |
| `trim(s)`                         | string   | Trim leading and trailing whitespace           |
| `ltrim(s)`                        | string   | Trim leading whitespace                        |
| `rtrim(s)`                        | string   | Trim trailing whitespace                       |
| `substr(s, start, len)`           | string   | Substring (0-based start)                      |
| `reverse(s)`                      | string   | Reverse string                                 |
| `replace(s, from, to)`            | string   | Replace all occurrences                        |
| `replace_all(s, from, to)`        | string   | Alias for replace                              |
| `replace_range(s, start, len, v)` | string   | Replace a byte range                           |
| `insert(s, index, value)`         | string   | Insert at a byte index                         |
| `delete_range(s, start, len)`     | string   | Delete a byte range                            |
| `repeat(s, count)`                | string   | Alias for `str_repeat`                         |
| `count(s, sub)`                   | number   | Count non-overlapping substring occurrences    |
| `find_all(s, sub)`                | list     | Non-overlapping byte indexes of a substring    |
| `find_all_overlapping(s, sub)`    | list     | Overlapping byte indexes of a substring        |
| `count_overlapping(s, sub)`       | number   | Count overlapping substring occurrences        |
| `left(s, count)` / `str_take(s, count)` | string | Take leading UTF-8 codepoints when valid   |
| `right(s, count)`                 | string   | Take trailing UTF-8 codepoints when valid      |
| `str_drop(s, count)`              | string   | Drop leading UTF-8 codepoints when valid       |
| `normalize_space(s)`              | string   | Trim and collapse ASCII whitespace             |
| `center(s, width [, fill])`       | string   | Center text; UTF-8 valid strings use codepoints |
| `truncate(s, max_len [, suffix])` | string   | Truncate text; UTF-8 valid strings use codepoints |
| `zfill(s, width)`                 | string   | Left-pad with zeros after an optional sign     |
| `expand_tabs(s [, tabsize])`      | string   | Expand tabs to spaces                          |
| `chomp(s)`                        | string   | Remove one trailing line ending                |
| `split_lines(s)`                  | list     | Alias for `str_lines`                          |
| `line_count(s)`                   | number   | Count logical lines like `str_lines`           |
| `indent(s, prefix [, first])`     | string   | Prefix lines; optional first-line flag         |
| `dedent(s)` / `unindent(s)`       | string   | Remove common leading spaces/tabs              |
| `surround(s, prefix [, suffix])`  | string   | Add paired prefix/suffix                       |
| `unwrap(s, prefix [, suffix])`    | string   | Remove paired prefix/suffix if both match      |
| `word_wrap(s, width [, break_long])` | string | Wrap ASCII words to a byte width              |
| `shorten(s, width [, suffix])`    | string   | Shorten at a word boundary                     |
| `snake_case(s)` / `kebab_case(s)` | string   | Convert ASCII words to delimited field names   |
| `camel_case(s)` / `pascal_case(s)` | string  | Convert ASCII words to camel/Pascal case       |
| `slugify(s)`                      | string   | Convert ASCII words to a URL slug              |
| `strip(s)` / `lstrip(s)` / `rstrip(s)` | string | Trim aliases                              |
| `strip_prefix(s, prefix)`         | string   | Remove prefix if present                       |
| `strip_suffix(s, suffix)`         | string   | Remove suffix if present                       |
| `padStart(s, width [, fill])`     | string   | JS-style left padding alias                    |
| `padEnd(s, width [, fill])`       | string   | JS-style right padding alias                   |
| `split_whitespace(s)`             | list     | Split ASCII whitespace-separated words         |
| `split_once(s, delim)`            | list     | Split once at first delimiter                  |
| `rsplit_once(s, delim)`           | list     | Split once at last delimiter                   |
| `split_limit(s, delim, maxsplit)` | list     | Split from the left with a split limit         |
| `rsplit(s, delim [, maxsplit])`   | list     | Split from the right                           |
| `contains(s, sub)`                | number   | 1 if s contains sub, else 0                   |
| `starts_with(s, prefix)`          | number   | 1 if s starts with prefix                     |
| `ends_with(s, suffix)`            | number   | 1 if s ends with suffix                       |
| `index_of(s, sub)`                | number   | First index of sub in s (-1 if not found)     |
| `last_index_of(s, sub)`           | number   | Last index of sub in s (-1 if not found)      |
| `find(s, sub [, start])`          | number   | Forward search with optional start byte       |
| `rfind(s, sub [, end])`           | number   | Reverse search with optional exclusive end    |
| `slice(s, start [, end])`         | string   | Byte slice; negative indices count from end   |
| `char_at(s, index)`               | string   | Single byte at index as a string              |
| `byte_at(s, index)`               | number   | Byte value at index                           |
| `byte_length(s)`                  | number   | Byte length alias                             |
| `utf8_slice(s, start [, end])`    | string   | UTF-8 codepoint slice with negative indices   |
| `ord(s [, index])`                | number   | UTF-8 codepoint value                         |
| `chr(codepoint)`                  | string   | UTF-8 string from one codepoint               |
| `from_codepoint(cp...)`           | string   | UTF-8 string from codepoints                  |
| `codepoint_at(s, index)`          | number   | Alias for indexed `ord`                       |
| `is_empty(s)`                     | number   | 1 if s has zero bytes                         |
| `is_blank(s)`                     | number   | 1 if s is empty or ASCII whitespace only      |
| `is_ascii(s)`                     | number   | 1 if all bytes are ASCII                      |
| `is_digit(s)`                     | number   | 1 if non-empty ASCII digits only              |
| `is_hex(s)`                       | number   | 1 if non-empty ASCII hex digits only          |
| `is_alpha(s)`                     | number   | 1 if non-empty ASCII letters only             |
| `is_alnum(s)`                     | number   | 1 if non-empty ASCII letters/digits only      |
| `is_space(s)`                     | number   | 1 if non-empty ASCII whitespace only          |
| `is_printable(s)`                 | number   | 1 if ASCII printable or common whitespace     |
| `is_lower(s)`                     | number   | 1 if lowercase-only among cased ASCII chars   |
| `is_upper(s)`                     | number   | 1 if uppercase-only among cased ASCII chars   |
| `constant_time_eq(a, b)`          | number   | Byte equality without early exit              |
| `html_escape(s)`                  | string   | Escape HTML-sensitive characters              |
| `html_unescape(s)`                | string   | Decode common HTML entities                   |
| `json_escape(s)`                  | string   | Escape JSON string literal content            |
| `json_unescape(s)`                | string   | Decode JSON string literal escapes            |
| `url_encode(s)`                   | string   | Percent-encode UTF-8 bytes                    |
| `url_decode(s)`                   | string   | Decode percent escapes                        |
| `base64_encode(s)`                | string   | Base64 encode bytes                           |
| `base64_decode(s)`                | string   | Base64 decode bytes into a string             |
| `base64url_encode(s)`             | string   | URL-safe Base64 encode without padding        |
| `base64url_decode(s)`             | string   | URL-safe Base64 decode into a string          |
| `hex_encode(s)`                   | string   | Lowercase hex encode bytes                    |
| `hex_decode(s)`                   | string   | Hex decode bytes into a string                |
| `bytes(s)`                        | bytes    | Binary byte buffer                            |
| `from_bytes(bytes/list/vector)`   | string   | Build a string from byte values               |
| `template_render(t, data)`        | string   | Render a Mustache template from script data   |
| `template_render(t, data, parts)` | string   | Render with partial templates from a map      |
| `mustache_render(t, data)`        | string   | Alias for `template_render`                   |
| `s[start..end]`                   | string   | Slice (exclusive end, 0-based)                |

```js
lower("HeLLo")              // → "hello"
"HeLLo".lower()             // → "hello" (dot-style)
"hello world".substr(6, 5)  // → "world"
"banana".replace("a", "o")  // → "bonono"
"hello"[1..4]               // → "ell"
```

### Mustache Template Rendering

`template_render(template, data [, partials])` renders Mustache syntax against
native Toad values. Maps provide field lookup and dotted paths; lists and
vectors drive sections; scalars render as text; functions act as Mustache
lambdas. `{{name}}` escapes HTML-sensitive characters, while `{{{name}}}` writes
raw output. Missing fields and missing partials render empty text.
Partial names may use dotted paths into the partial map.

```js
data = map{
  name: "Ada",
  items: list(map{name: "one"}, map{name: "two"})
};
partials = map{item: "{{name}};"};
template_render("{{#items}}{{>item}}{{/items}}", data, partials)
// → "one;two;"
```

### Dot-Style String Methods

Strings support dot-style member calls. The expression `s.method(args)` is equivalent to `method(s, args)`.

| Dot-style | Equivalent | Returns |
|---|---|---|
| `s.length()` / `s.size()` | `len(s)` | number |
| `s.indexOf(sub)` | `index_of(s, sub)` | number |
| `s.substr(start [, len])` | `substr(s, start, len)` | string |
| `s.toUpper()` | `upper(s)` | string |
| `s.toLower()` | `lower(s)` | string |
| `s.upper()` | `upper(s)` | string |
| `s.lower()` | `lower(s)` | string |
| `s.trim()` | `trim(s)` | string |
| `s.ltrim()` | `ltrim(s)` | string |
| `s.rtrim()` | `rtrim(s)` | string |
| `s.reverse()` | `reverse(s)` | string |
| `s.replace(from, to)` | `replace(s, from, to)` | string |
| `s.contains(sub)` | `contains(s, sub)` | number |
| `s.starts_with(prefix)` | `starts_with(s, prefix)` | number |
| `s.ends_with(suffix)` | `ends_with(s, suffix)` | number |
| `s.split(delim)` | `split(s, delim)` | vector |

```js
name = "Hello World";
name.length()              // → 11
name.toLower()             // → "hello world"
name.indexOf("World")      // → 6
name.contains("World")     // → 1
name.substr(0, 5)          // → "Hello"
name.replace("World", "Toad")  // → "Hello Toad"
```

---

## Built-in Functions — Vector

| Function                          | Returns  | Description                                    |
|-----------------------------------|----------|------------------------------------------------|
| `[a, b, c]`                       | vector   | Vector literal                                 |
| `v[i]`                            | number   | Element access (0-based)                       |
| `v[s..e]`                         | vector   | Slice (exclusive end, 0-based)                |
| `size(v)`                         | number   | Number of elements                             |
| `len(v)`                          | number   | Alias for `size`                               |
| `avg(v)`                          | number   | Average of all elements                        |
| `sum(v)`                          | number   | Sum of all elements                            |
| `min(v)`                          | number   | Minimum element                                |
| `max(v)`                          | number   | Maximum element                                |
| `sort(v)`                         | vector   | Sorted copy (ascending)                        |
| `split(s, delim)`                 | vector   | Split string into numeric vector               |
| `vector_find_all(v, val)`         | vector   | All indices of val in v                        |
| `vector_find_value(v, val)`       | number   | First index of val in v (-1 if not found)      |

```js
v = [10, 20, 30, 20, 10];
idx = vector_find_value(v, 20);     // → 1.0 (first occurrence)
all_idxs = vector_find_all(v, 20);  // → [1.0, 3.0] (all indices)
```

```js
v = [1, 2, 3, 4, 5];
v[2]       // → 3.0
v[1..4]    // → [2, 3, 4]
avg(v)     // → 3.0
v.avg()    // → 3.0 (dot-style)
sum(v)     // → 15.0
v.sum()    // → 15.0 (dot-style)

// Toad: parse CSV into vector
prices = split("100,102,104", ",");
prices[0]  // → 100.0
```

### Dot-Style Vector Methods

Vectors and lists expose the [array methods](language-guide.md#array-methods)
and support indexed access. Registered functions that accept the receiver
as their first parameter may also use dot syntax.

| Method | Result |
|---|---|
| `length()`, `size()` | Element count |
| `push(...items)`, `pop()` | Edit the receiver and return the new length or removed item |
| `at(index)`, `slice(start, end)`, `join(separator)` | Item, subsequence or string |
| `includes(x, start?)`, `indexOf(x, start?)`, `lastIndexOf(x, start?)` | Membership or index |
| `find`, `findLast`, `findIndex`, `findLastIndex` | First or last matching item or index |
| `map`, `filter`, `some`, `every`, `forEach`, `reduce`, `reduceRight` | Callback operations over a snapshot |
| `concat`, `flat(depth?)`, `flatMap`, `toReversed` | New sequence |
| `sort(compare?)`, `toSorted(compare?)` | Stable sorted copy |
| `keys()`, `values()`, `entries()` | Materialized sequences |

`Array.of<T>` checks every argument. `Array.from<T>` checks input elements
and `Array.from<T, U>` also checks the mapper's outputs. `map<U>` and
`flatMap<U>` constrain output elements, while `reduce<U>` and
`reduceRight<U>` require an initial value and check the accumulator.

`Array.from` accepts an iterable and an optional mapper. `Array.of` and
`Array.isArray` construct and test sequences. `Object.keys`, `Object.values`,
`Object.entries`, `Object.fromEntries` and `Object.hasOwn` operate on
records or entries. See the [collection examples](language-guide.md#array-and-object-helpers).

Registry-dispatched methods (any registered function accepting a vector):

| Dot-style | Equivalent | Returns |
|---|---|---|
| `v.sum()` | `sum(v)` | number |
| `v.avg()` / `v.mean()` | `avg(v)` | number |
| `v.min()` | `min(v)` | number |
| `v.max()` | `max(v)` | number |
| `v.median()` | `median(v)` | number |
| `v.skewness()` | `skewness(v)` | number |
| `v.kurtosis()` | `kurtosis(v)` | number |
| `v.cumsum()` | `cumsum(v)` | vector |

The dispatch chain tries: `vec_method` → `stats.method` → `math.method` → global registry. When the `fin` module is loaded, `ta.method` and `ts.method` are also checked (see `module.fin.md`).

```js
prices = [100, 102, 98, 105, 103];
prices.push(107);           // prices = [100, 102, 98, 105, 103, 107]
prices.length()             // → 6
prices.avg()                // → 102.5
prices.sort()               // → [98, 100, 102, 103, 105, 107]
prices.indexOf(98)          // → 2
last = prices.pop();        // last = 107, prices shrinks
```

---

## Safety & Resource Limits

| Counter | Raw engine environment | Default Script context |
|---|---:|---:|
| `max_recursion` | 100 | 100 |
| `max_loop_iterations` | 10,000 | `UINT32_MAX` |
| `max_nodes` | 100,000 | `UINT32_MAX` |

Use explicit host limits and [memory policy](advanced/memory-policy.md)
for workloads that run repeatedly. A native host or plugin can allocate
outside interpreter accounting. These limits do not isolate untrusted code.

### `assert(cond, msg?)`

A false condition stops the run. The optional message must be a string and
is included in the host error. Use `throw` for catchable failures.
