# Toad Language Guide

Toad uses TypeScript-like syntax with an embedded AST runtime. This guide describes the DSL's own contracts. See the [typed pipeline example](../examples/typed_pipeline.toad) for a runnable program.

---

## Table of Contents

1. [Data Types](#data-types)
2. [Variables and Constants](#variables-and-constants)
   - [Type annotations and inference](#type-annotations-and-inference)
3. [Operators](#operators)
4. [Control Flow](#control-flow)
5. [Functions](#functions)
6. [Collections](#collections)
7. [Object-Oriented Programming](#object-oriented-programming)
8. [Modules and Imports](#modules-and-imports)
9. [Advanced Features](#advanced-features)
10. [Error Handling](#error-handling)
11. [Safety and Limits](#safety-and-limits)

---

## Data Types

Toad supports native scalar and container data types:

### Number

64-bit floating point numbers:

```javascript
var integer = 42;
var decimal = 3.14159;
var scientific = 1.5e10;
var negative = -273.15;
```

Integer literals use signed `int64` values, from `-9223372036854775808` through `9223372036854775807`:

```javascript
var count = 42;
```

### Boolean

`true` and `false` are native `bool` values. They can still participate in numeric contexts as `1` and `0`.

### String

Strings contain UTF-8 bytes. Both quote styles support `\xNN`, `\uNNNN`,
paired UTF-16 surrogate escapes, and `\u{...}` code points. Invalid escapes
produce a source location. A string value may contain a zero byte. A map
key or file path must be representable as a NUL-terminated string.

```javascript
var greeting = "Hello, World!";
var message = 'Single quotes work too';
var template = `Template strings`;
```

### Regular Expression

Use `regex.*` functions, `RegExp(...)`, or `/pattern/flags` literals for regular
expression matching:

```javascript
var phone = /\d{3}-\d{4}/;
var ok = phone.test("555-1234");          // 1
var pos = phone.search("call 555-1234");  // 5
var info = phone.exec("call 555-1234");   // map/object with matched span
var ci = /abc/i.test("ABC");              // 1
```

A regex literal is parsed as `RegExp("pattern", "flags")`, so it has the same
methods and limits as the existing `RegExp` object API. The `i` flag enables
case-insensitive matching. Use `\/` for a literal slash inside the pattern.
Arithmetic division remains `10 / 2`.

### Vector

Homogeneous arrays of numbers:

```javascript
var prices = [100, 102, 104, 103, 105];
var empty = [];
var range = [1, 2, 3, 4, 5];
```

### Map

Hash-based key-value pairs:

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

A plain object is a dynamic record returned by the host. Use a class when
the script needs declared field types and a `map` for arbitrary keys.

```javascript
class User {
    constructor(public name: string, public age: int64) {}
}
let user = new User("Alice", 30);
print(user.name);    // Alice
print(user["age"]);  // 30
```

### Datetime

Parsed date-time values are native `datetime` values:

```javascript
var dt = datetime("Sat, 04 Mar 2006 13:27:54 GMT");
dt.year;                 // 2006
datetime.to_time(dt);    // 1141478874
datetime_string(dt);     // RFC822/HTTP GMT text
```

### Date, Time, and Duration

Use `date.parse`, `time.parse`, and `duration.parse` when the script needs
native values instead of the legacy Unix timestamp returned by `date(str)`:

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

Use `decimal.parse` for exact fixed-point values when binary floating point is
not appropriate:

```javascript
var price = decimal.parse("123.4500");
price.mantissa;              // 12345
price.scale;                 // 2
decimal.to_string(price);    // "123.45"
price.to_string();           // "123.45"
```

Decimal values compare after normalizing trailing fractional zeroes, so
`decimal.parse("123.4500") == decimal.parse("123.45")`.

### List

Heterogeneous collections (mixed types):

```javascript
var mixed = list("hello", 42, [1, 2, 3], map{key: "value"});
var item = mixed[0];  // "hello"
```

### Null

Represents absence of value:

```javascript
var empty = null;
var nothing = null;
```

### Built-in Constants

| Constant | Value | Description |
|----------|-------|-------------|
| `pi` | 3.14159265358979… | π (pi) |
| `e` | 2.71828182845904… | Euler's number |
| `inf` | ∞ | Positive infinity |
| `nan` | NaN | Not a Number |
| `true` | true | Boolean true |
| `false` | false | Boolean false |
| `null` | null | Null value |

### Type Introspection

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
is_object(obj)      // 1 for host/parser plain objects
is_null(null)       // 1 (true)
```

---

## Variables and Constants

### Variable Declaration

```javascript
// Using 'var' keyword
var x = 10;
var name = "Alice";

// Scoped to the enclosing block
let y = 20;
let message = "Hello";

// Without keyword (implicit declaration)
z = 30;
```

`var` belongs to the enclosing function or script. Its binding is available
as `null` before initialization. A block reserves its `let` and `const`
names on entry. Reading or writing one before its declaration executes
raises an error, even if an outer scope has the same name. A loop creates
a distinct captured `let` binding for each iteration. Assignment without
a declaration updates the nearest binding or creates a function-local name.

A declaration may mix names and destructuring patterns. Initializers run
from left to right. A later `let` or `const` name is already reserved, so
`let a = b, b = 1` fails even when an outer `b` exists. Each `const` needs
its own initializer. An exported declaration exports every bound name.

```typescript
let base: number = 40, fee = 2, answer = base + fee;
const [a, b] = [20, 1], doubled = 2 * (a + b);
```

### Constants

A constant requires an initializer. Reassignment and direct collection edits through a `const` binding, including `push` and `pop`, raise errors. Instances retain object identity across bindings.

```javascript
const PI = 3.14159;
const MAX_SIZE = 1000;

// PI = 3.14;  // Error: cannot reassign constant
```

### Assignment Operators

```javascript
x = 10;      // Simple assignment
x += 5;      // x = x + 5  (15)
x -= 3;      // x = x - 3  (12)
x *= 2;      // x = x * 2  (24)
x /= 4;      // x = x / 4  (6)
x %= 4;      // 2
x **= 3;     // 8
x ^= 2;      // 64
```

Prefix and postfix `++` and `--` accept numeric variables, fields and indexed
locations. The postfix form returns the old value. In `rows[i++].cost += delta`,
the index expression runs once. Replacing the receiver during evaluation
invalidates the write for a value container.

Logical assignment evaluates its target once. `x ??= rhs` runs the right side
only for `null`. `x ||= rhs` selects a false value, and `x &&= rhs` selects
a true value under the [condition rules](#container-contract). A skipped
update returns the original value, even for a constant. A selected write
keeps the usual constant and type checks.

```javascript
let label: string | null = null;
label ??= "ok";
let size: number = label.length;
let rows = [{amount: 0}];
let i = 0;
rows[i++].amount ||= 40;
let answer = rows[0].amount + size;
```

### Destructuring Assignment

Extract values from vectors and maps:

```javascript
// Vector destructuring
var [a, b, c] = [10, 20, 30];
// a = 10, b = 20, c = 30

// Skip elements
var [first, , third] = [1, 2, 3];
// first = 1, third = 3

// Rest parameter
var [head, ...tail] = [1, 2, 3, 4, 5];
// head = 1, tail = [2, 3, 4, 5]

// Map destructuring
var {name, age} = {name: "Alice", age: 30};
// name = "Alice", age = 30

// Nested destructuring
var [[x, y], z] = [[1, 2], 3];
// x = 1, y = 2, z = 3
```

---

A destructuring default runs only for an absent element or field. An
explicit `null` is preserved. An object pattern can rename a field,
capture the remaining properties, or nest an array pattern.

```javascript
let {amount: price, fee = 2, ...rest} = {amount: 40, currency: "USD"};
let total = price + fee;
```

Array patterns also read strings by Unicode code point, sets, typed arrays
and synchronous generators. A skipped position consumes one item. Only
`...tail` collects the remainder. Finishing a prefix, even `[]`, closes
the iterator. A generator's final return value never fills a missing slot.
Use `for await...of` for async generators.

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

Here `head` is 40 and the generator runs its `finally` before control
passes to the next statement. Reading the second item is unnecessary.
An assignment to existing variables stages the selected values until
matching and iterator closing succeed. Side effects of a default remain
visible if a later step throws.

### Type annotations and inference

Use annotations on bindings, parameters and results. A validation pass
catches incompatible known types before any script statements run.
Values supplied later by a host, a separate program or dynamic code cross
the explicit contract at execution time. Implicit assignments and untyped
`var` remain useful at dynamic boundaries.

```javascript
interface Quote { symbol: string; price: number; fee?: number }
type Pair<T> = [string, T];
type Result = {ok: true; quote: Quote} | {ok: false; message: string};

function read(r: Result): number {
    if (!r.ok) return 0;
    return r.quote.price + (r.quote.fee ?? 0);
}
function second<T>(p: Pair<T>): T { return p[1]; }
let q: Quote = {symbol: "ABC", price: 40, fee: 2};
let answer: number = second<number>(["total", read({ok: true, quote: q})]);
```

- `number` accepts both `int64` and floating values. `int64` preserves signed
  integer precision. Dense numeric literals use a vector when every value
  fits. An explicit integer array or tuple restores integer element tags on
  binding and across typed calls, yields and resumptions. A mixed literal
  uses a list.
- Aliases, generic classes, methods, functions and arrows, `extends` constraints, structural
  record fields and methods, callable signatures, tuples, arrays,
  primitive literals and unions are supported. Use a tag comparison, a
  `switch`, `typeof` or a null check to narrow a union. Missing optional
  properties read as `null`. The checker merges assignments from branches
  that can reach the next statement. Filling a nullable variable with `??=`
  can make it safe to read on that path. Future writes still use its full
  declared type.
- Mutable `let` initializers widen literals. A scalar `const` can preserve
  its literal type. Inferred types help compilation within one program.
  Explicit annotations and the arguments of generic instances persist as
  runtime contracts. Functions and captured variables keep those contracts
  after their source is replaced.
- Tuple labels describe positions. In `[id: number, label?: string]` the
  second item may be absent. Reading that slot gives `null`. Reading beyond
  the declared positions is an error unless there is a rest array.
  `[tag: string, ...values: int64[]]` permits a variable number of integers.
  `push` checks the entire batch before changing the tuple, and `pop` cannot
  remove the required prefix.
- For a union of arrays, all elements in one `push`
  must fit a single variant together with the existing contents. Replace a
  whole discriminated record to change its tag.
- Type computation uses a bounded validation pass. Declaration files and
  general symbolic evaluation of open type parameters are outside this subset.

### Recursive data types

Records, arrays, tuples and string dictionaries can refer back to a type
alias or interface. A field can lead back through another declaration.
Narrow an optional link before following it.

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

A generic edge must keep the same arguments, as in
`type Tree<T> = {value: T, children: Tree<T>[]};`. The checker rejects
`type Loop = Loop | null;` and cycles in `extends`. Using `Tree<T[]>` as
a child of `Tree<T>` also fails during validation.

A type can be recursive even when the input must be finite. Runtime checks
allow at most 96 nested type levels (including union alternatives) and
65,536 recursive references per check. A cyclic chain without a terminal
value reaches the limit and raises a catchable type error.

### Type predicates

Use `x is T` as a boolean return annotation on a named parameter. The
checker narrows a variable on both branches of a direct call. It also
tracks the surviving branch after an early return.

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

A predicate on the first callback parameter narrows the results of
`filter`, `find` and `findLast`. A search can still return `null`. The
runtime checks both true and false against the argument at function
entry. For example, a predicate for `string` that rejects the empty
string raises a type error. Use an ordinary boolean for a stricter filter.

### Assertion functions

An assertion narrows a variable after a direct call returns normally.
Use `asserts x is T` for a type check or `asserts condition` for a truth
check. A successful call returns `null` and has type `void`. Exceptions
from the body propagate unchanged.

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

The runtime checks the original argument on normal exit. Changing a
local parameter cannot prove the claim about its caller. Ordinary records
use value semantics. Shared class instances reflect field updates.
Optional calls, spreads before the subject and potentially effectful
arguments after it prevent narrowing. A subsequent write invalidates the
old proof.

### Checked expressions and readonly data

`value as T` requests a type and `value satisfies T` checks compatibility
while retaining the inferred shape. Both forms check dynamic inputs at
runtime. Neither converts a string to a number. A postfix `!` checks for
`null` when the expression executes. A failed check throws a type error.

`readonly x` protects replacement of a property. `Readonly<T>` protects
the top level of a record or sequence. Use `readonly number[]`,
`ReadonlyArray<number>` or `readonly [number, string]` for a read-only
sequence. `as const` preserves literal types and protects nested literal
members too. It is a contract on an expression or binding. Host objects
can have other owners.

```javascript
interface Price { readonly cents: number }
let source = {cents: 42, symbol: "ABC"} satisfies Price;
let label: string = source.symbol;
let config = {limits: [40, 2]} as const;
function read(x: Price | null): number { return x!.cents; }
let answer = read(source as Price);
```

### Declaring host values

Use `declare const` for data already bound by the host, an earlier script
or an enclosing block. The declaration is visible throughout its block.
It requires a type for each name and permits no initializer. It creates no
runtime slot. Each read uses the current binding and checks its declared
type. Reading a missing binding or a value of the wrong type raises an error.

```typescript
let samples = [19, 21], fee = 2;
{
    declare const samples: number[], fee: number;
    answer = samples.reduce<number>((s, n) => s + n, fee);
}
```

In an embedded script the host can provide the inputs with `toad_script_bind_vec`
and `toad_script_bind_num` before executing a compiled plan. The contract travels
with each read in retained functions and generators. The declaration prevents
reassignment and direct edits to the bound collection. A local copy has its own
binding. For a large vector read repeatedly in a loop, assign it to a local
once before the loop to avoid checking every element at each read.

### Declaring host functions

Use `declare function` in a block for a named function supplied by a host,
a built-in or an earlier script. The signature is available throughout
the block. It installs no runtime binding. Register a host implementation
with `toad_script_bind_func` before execution. Each execution resolves
the name in its own context.

```javascript
declare function abs(value: number): number;
let values: Parameters<typeof abs> = [-42];
let answer: ReturnType<typeof abs> = abs(...values);
```

Optional parameters, a final rest array, type parameters, predicates
and assertions follow the ordinary signature rules. After a spread, the
runtime checks the actual argument count and types before dispatch and
checks the result before handing it to the caller. A `void` declaration
discards the result. Use a direct call in the source, for example
`values.map(x => abs(x))`. A bare host function name is not a script value.
Declarations are local to the script. The runtime does not load `.d.ts` files.

### Generic interfaces and type operators

```javascript
interface Box<T> { readonly value: T }
interface Quote<T extends number> extends Box<T> { fee?: T }
type Row = Quote<number>;
type Update = Partial<Pick<Row, "fee">>;
let quote: Row = {value: 40};
let patch: Update = {fee: 2};
let key: keyof Row = "value";
let amount: Row["value"] = quote.value;
let answer = amount + (patch.fee ?? 0);
```

| Form | Effect |
|---|---|
| `Partial<R>`, `Required<R>` | Make all top-level record fields optional or required. Preserve existing readonly flags. |
| `Pick<R, K>`, `Omit<R, K>` | Keep or remove a set of string literal keys. `Pick` requires the selected fields to exist. |
| `Record<K, V>` | Require each key in a finite string literal union. `Record<string, V>` accepts arbitrary string keys and checks every present value, including later writes. |
| `keyof R` | Get the declared field names of a record or `string` for an open dictionary. A union exposes only common fields. |
| `typeof binding` in a type | Use a known binding type without evaluating the binding. |
| `R["field"]`, `R[keyof R]` | Select a field type or the union of field types. A missing optional field contributes `null`. |
| `T[0]`, `T[number]` | Select a tuple position or the element type of a tuple or array. |
| `Extract<T, U>`, `Exclude<T, U>` | Keep or remove the alternatives of `T` assignable to `U`. |
| `NonNullable<T>` | Remove `null` alternatives. In this DSL `undefined` denotes the same type. |
| `Awaited<T>` | Unwrap nested `Promise` result types without consuming a handle. |
| `Parameters<F>`, `ReturnType<F>` | Get a callable's argument tuple or result. Optional parameters allow shorter tuples. A rest array becomes the tuple tail. |

These operations work in generic function, method and callable signatures.
When the shape depends on a parameter, the checker resolves the operation
with each call's type arguments. A dynamic argument or result still passes
through the specialized runtime check. A key into an unconstrained `T`
must be constrained by `keyof T` or selected in a matching conditional arm.
A dictionary read may miss, so use `counts[name] ?? 0` when a key is optional.

### Intersections, conditional types and mapped records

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

`A & B` requires both shapes. It binds more tightly than `|`. Intersecting
a union with a record applies the record to each alternative. Shared fields
must satisfy both declarations. A required or readonly field stays required
or readonly when combined with a weaker declaration.

`T extends U ? X : Y` tests assignability. A bare type parameter `T`
distributes over the alternatives of a union. The selected branch sees the
current alternative, so `Payload<Reply>` reads `value` only where it exists.
Use `[T] extends [U]` to test the union as a whole. An unselected branch
still needs valid type names.

`{[K in Keys]: V}` binds `K` separately for each string literal key.
The domain `string` gives an open dictionary, also written
`{[key: string]: V}`. A direct copy `{[K in keyof T]: T[K]}` preserves
declared optional and readonly properties. Add them with `?` and `readonly`
or remove them with `-?` and `-readonly`. Removing optionality requires
the field to exist. An explicit `null` in its declared type stays valid.

`infer` captures the matching type in the true branch. A constraint such
as `infer N extends number` selects the false branch on a mismatch. You
can extract record members, array elements, tuple prefixes and tails,
callable parameters and results, and arguments of generic types. A repeated
name collects the matching candidates into a union. A failed alternative
contributes no candidates.

```javascript
type Amount<T> = T extends {value: infer N extends number} ? N : never;
type Totals<T> = {
    [K in keyof T as K extends "label" ? never : K]: Amount<T[K]>
};
type Quote = {label: string; base: {value: 40}; fee: {value: 2}};
let totals: Totals<Quote> = {base: 40, fee: 2};
let answer = totals.base + totals.fee;
```

The optional `as` clause in a mapped type computes the output name.
`never` omits a key. A union of string literals creates several properties.
The value expression still uses the original key. When several inputs map
to the same key the result accepts the union of their values. It is required
if any input is required and readonly if any input is readonly, subject to
the explicit modifiers of the mapping.

Generic parameters may have trailing defaults, including references to
earlier parameters as in `<T = number, U = T[]>`. When a call omits all
type arguments, inference takes priority over defaults. Supplying an
explicit prefix fixes omitted trailing parameters to their defaults.
Constraints apply to explicit, inferred and defaulted arguments. The
checker resolves free names at the declaration and actual arguments at
the use site.

### Generic callbacks and conditional results

The array methods, `Array.from` and `sort` infer callback types from the
available element, index and accumulator arguments. Each call keeps its
own type arguments. For `T | null`, a known `null` alternative is removed
before inferring `T`. The following example produces 42.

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

In `amount`, `V` is local to the matching branch. Only that branch reads
the field's type. The checker rejects a fixed literal return that cannot
satisfy all possible concrete branches. Branches that depend on runtime
data are checked against the selected result at the call boundary.
An explicitly annotated array and a named generic callback can also be
used by a later script in the same context.

### Template literal types and generic keys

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

`K extends keyof T` restricts the key to names available on the object.
`T[K]` selects the corresponding value type at the call. The same rule
applies to a retained closure or a suspended generator. Arrays accept
integer keys. A fixed tuple exposes only its declared positions.

Template literal types combine literal alternatives. For example,
`` `id-${1 | 2}-${boolean}` `` expands to four strings. Open `string` and
`number` slots keep a pattern that also checks dynamic input. Numeric
slots accept signed decimal text with an optional decimal point and
exponent. An `int64` slot requires an integer in range. The types
`Uppercase`, `Lowercase`, `Capitalize` and `Uncapitalize` share the string
module's ASCII and Latin-1 case mappings.

A final delimiter must match the end of the string. An interior delimiter
uses the first occurrence. Between two adjacent captures, the left one
takes one UTF-8 code point. `infer N extends number` and
`infer B extends boolean` convert a matching capture to a literal type.
The type expansion limit counts generated text as well as alternatives.

### Enums

```javascript
enum Status { Waiting = 40, Running, Done }
enum Action { Start = "start", Stop = "stop" }
let key: keyof typeof Status = "Done";
let value: Status.Done = Status.Done;
let action: Action = Action.Start;
let label = Status[42];
```

An integer sequence starts at zero by default and increments from the last
integer. A member can reuse a previous value. After a string member, supply
an explicit initializer. Integer members support reverse lookup. Duplicate
values use the last name for that lookup. String members have no reverse
mapping. Enum bindings expose immutable tables and enum types accept the
declared literal values. `keyof typeof Status` contains the member names.

Use `const enum` when every read names a member directly. The validator
replaces each dot or string literal lookup with its integer or string value.
The enum has no runtime table. Dynamic indices, reverse lookups, exporting
the enum as a value and writes are errors. `keyof typeof` works during
validation. Closures keep the resolved values after a script is replaced.

```javascript
const enum Stage { Open = 40, Busy, Done, Label = "done" }
let answer: Stage.Done = Stage["Done"];
let label: Stage = Stage.Label;
```

## Operators

### Arithmetic Operators

```javascript
x + y    // Addition
x - y    // Subtraction
x * y    // Multiplication
x / y    // Division
x % y    // Modulo
x ** y   // Power, grouped from the right
x ^ y    // The same power operation in Toad
```

### Comparison Operators

```javascript
x == y   // Equal
x != y   // Not equal
x === y  // Strict comparison
x !== y  // Strict inequality
x < y    // Less than
x <= y   // Less than or equal
x > y    // Greater than
x >= y   // Greater than or equal
```

Strict equality keeps booleans separate from numbers. Exact numeric
comparisons can match across `int64` and floating representations, so
`1 === 1.0` is true and `true === 1` is false.

### Logical Operators

```javascript
// Word form
x and y  // Logical AND
x or y   // Logical OR
not x    // Logical NOT

// Symbol form (equivalent)
x && y   // Logical AND
x || y   // Logical OR
!x       // Logical NOT
```

### Special Operators

#### Ternary Operator

```javascript
var result = condition ? value_if_true : value_if_false;

var status = age >= 18 ? "Adult" : "Minor";
```

#### Pipe Operator

Pass value as first argument to next function:

```javascript
// Traditional nesting
var result = sum(filter(map(data, f), g));

// With pipe operator
var result = data |> map(f) |> filter(g) |> sum();

// Real example
prices |> ta.sma(20) |> ta.rsi(14);
// Equivalent to: ta.rsi(ta.sma(prices, 20), 14)
```

#### Optional Chaining

Safe property access that returns null instead of error:

```javascript
var user = map{
    name: "Alice",
    address: map{city: "NYC"}
};

var city = user?.address?.city;  // "NYC"
var zip = user?.address?.zip;    // null (no error)

var missing = null;
var value = missing?.property;   // null (no error)
```

Optional access also covers `items?.[i]` and `callback?.(arg)`. A null
receiver skips the index or argument expression. A defined receiver
still checks bounds and callability.

#### Nullish Coalescing

`??` treats only `null` as absent, preserves `0`, `false`, and empty strings,
and short-circuits the right-hand expression. It is not equivalent to the
boolean-returning `or` operator.

```javascript
var configured = null;
var timeout = configured ?? 30;  // 30
var zero = 0 ?? 30;              // 0
```

#### Spread Operator

Expand elements in function calls or array literals:

```javascript
var arr = [2, 3, 4];
sum(1, ...arr, 5);  // sum(1, 2, 3, 4, 5)

var combined = [1, ...arr, 5];  // [1, 2, 3, 4, 5]
```

---

## Control Flow

### If Statement

```javascript
if (condition) {
    // code
}

if (condition) {
    // code
} else {
    // code
}

if (condition1) {
    // code
} else if (condition2) {
    // code
} else {
    // code
}
```

### While Loop

```javascript
var i = 0;
while (i < 10) {
    print(i);
    i += 1;
}
```

### Do-While Loop

```javascript
var i = 0;
do {
    print(i);
    i += 1;
} while (i < 10);
```

### For Loop

```javascript
// Traditional for loop
for (var i = 0; i < 10; i += 1) {
    print(i);
}

// For-in loop (iterate over vector)
for (item in [10, 20, 30]) {
    print(item);
}
```

A traditional `for` can use a declaration list or several expressions in
its initializer, and a list of updates. They run in source order. A closure
created by an initializer keeps that original binding. Each iteration gets
a fresh set of `let` bindings. Commas here separate entries in the loop
header. There is no general comma operator in expressions.

```typescript
let answer = 0;
for (let i = 0, j = 20; i < 2; i++, j++) {
    answer += i + j;
}
```

### Iterating over values

```javascript
let total = 0;
for (const [label, n] of [["one", 1], ["two", 2]]) {
    total += n;
}
```

`for...of` visits values in arrays, maps, strings and generators. Strings
iterate by UTF-8 code point. `for...in` visits map keys and keeps the DSL's
element iteration for lists and vectors. Mutable collections are read
from a snapshot. Breaking a generator loop requests iterator cleanup.

### Switch Statement

A `break` inside a case exits that switch. Execution then resumes after the switch.

```javascript
switch (status) {
    case 1:
        print("Active");
    case 2:
        print("Pending");
    case 3:
        print("Inactive");
    default:
        print("Unknown");
}
```

### Break and Continue

```javascript
for (var i = 0; i < 10; i += 1) {
    if (i == 5) continue;  // Skip 5
    if (i == 8) break;     // Stop at 8
    print(i);
}
```

Use a label to leave an enclosing loop or `switch`. Only loops accept
`continue label`. Write the label on the same line as the jump. Several
labels can name the same statement, and names are local to the function.
The runtime executes intervening `finally` blocks and closes iterators
for loops that were left, including `for await...of`.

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

## Functions

### Function Definition

```javascript
function add(a, b) {
    return a + b;
}

var result = add(5, 3);  // 8
```

### Shorthand Function Definition

```javascript
// Using assignment syntax
square(x) = x * x;
area(w, h) = w * h;

var result = square(5);  // 25
```

### Anonymous Functions

```javascript
var multiply = function(a, b) {
    return a * b;
};

var result = multiply(4, 5);  // 20
```

### Arrow Functions (Lambdas)

```javascript
// Single expression (implicit return)
var double = (x) => x * 2;
var add = (a, b) => a + b;

// No parameters
var getPI = () => 3.14159;

// Block body (explicit return)
var complex = (x) => {
    var temp = x * 2;
    return temp + 1;
};

// Usage
var result = double(5);  // 10
```

### Default Parameters

Default expressions run only for omitted arguments. They can read earlier parameters and captured bindings. If a default throws, the function body never runs.

```javascript
function greet(name = "World", greeting = "Hello") {
    return greeting + ", " + name + "!";
}

greet();                    // "Hello, World!"
greet("Alice");             // "Hello, Alice!"
greet("Bob", "Hi");         // "Hi, Bob!"
```

### Variadic Functions

Functions can accept variable number of arguments:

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

### Recursion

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

### Closures

Functions can capture variables from outer scope:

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

Ordinary methods receive `this` from the call. Arrows use the enclosing
`this`. Object method shorthand accepts typed, generic and default parameters.
Classes and object literals support `*items()`, `async read()` and
`async *rows()`. The method name `async()` is still an ordinary name. A
method called directly on a named map can update that binding. A temporary
map receiver is a value copy. See [closure lifetimes](CLOSURE_GUIDE.md).

### Synchronous generators

```javascript
function* scores(): Generator<number, number, number> {
    let extra = yield 40;
    return 40 + extra;
}
let it = scores();
let first = it.next();   // {done: false, value: 40}
let last = it.next(2);   // {done: true, value: 42}
```

A call binds the arguments. The body starts on `next()`. With
`Generator<Yield, Return, Next>`, checking `step.done` narrows `step.value`
to `Return` on completion and `Yield` while iterating. `yield*` delegates
iteration, and `throw(reason)` and `return(value)` resume with an abrupt
completion. Explicit close runs cleanup code. Discarding the final reference
reclaims storage without running script.

A suspended expression resumes with the argument of the next `next` call.
Completed operands keep their values. In this example the first input
chooses an index and the second supplies the increment.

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

Arithmetic, calls, spreads, literals, computed keys, loop headers and
`switch` labels can contain `yield`. Use parentheses to delimit the yielded
expression. Short-circuit operators and unselected branches skip their
operands. Replacing a selected receiver during a pause cancels the write
with an error. Function parameter defaults cannot suspend.

Destructuring defaults in the body run only for missing fields or items.
A present `null` is a value. The source is evaluated once. Earlier declarations
are visible to later defaults. Assigning to existing variables stages the
writes until the pattern completes.

```javascript
function* fill(): Generator<number, number, number> {
    const {base, fee = yield base} = {base: 40};
    return base + fee;
}
let request = fill();
request.next();
let answer = request.next(2).value;
```

### Async generators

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

In a scheduler-enabled context, `async function*` creates a lazy iterator.
Each `next(input?)`, `throw(reason)` or `return(value?)` submits one task
and returns a single-consumer handle. Await it to obtain `{done, value}`.
The type `AsyncGenerator<Y, R, N>` checks yielded values, return values
and inputs in that order. The iterator settles handles in `yield` and
`return` before checking those values. A request snapshots its input.
Requests on one iterator run in submission order, even when a step waits.

`for await...of` also accepts synchronous collections and generators of
handles. It awaits each item and closes an unfinished generator on an
early exit. `yield*` inside an async generator accepts either kind of
iterator. Synchronous loops and spread require synchronous sources.
A pending request and its nested tasks each need a free registry slot.
See [task ownership and limits](advanced/tasks.md).

### Async functions and Promise operations

```javascript
async function plusOne(n: number): Promise<number> { return n + 1; }
let values = await Promise.all([plusOne(19), Promise.resolve(22)]);
let answer = values[0] + values[1];
```

The executor in `new Promise<T>(executor)` runs immediately and may keep
its callbacks for later. The first resolution, rejection or uncaught throw
wins. Resolving with a handle claims it and checks its eventual value
against `T`. A variable, parameter or return type of `Promise<T>` can
supply the type when the constructor omits it.

```typescript
let pending = new Promise<number>((resolve, reject) => {
    timer.after(1, () => resolve(40));
});
let pair = await Promise.all<[number, number]>([pending, 2]);
let answer = pair[0] + pair[1];  // 42
```

The static methods take one optional type argument. For example,
`Promise.all<number>(items)` checks every element and
`Promise.all<[number, string]>(pair)` checks individual positions.
An unresolved constructor holds one slot until completion or cancellation.
Use `task.cancel(pending)` followed by `await` in a `try` block to collect
a cancelled task. An async executor gets a separate, automatically released
task. An exception from it rejects the still-pending result.

`then<Ok, Recovery>` specifies the successful and recovered result types.
Use `then<Ok>` or `catch<Recovery>` for a single contract. The selected
callback's value is checked after awaiting any handle it returns. A missing
or `null` fulfillment handler still checks the forwarded value against `Ok`.
An unhandled rejection keeps its original reason. Pass
typed callbacks individually. `finally` preserves the original result on
successful cleanup and takes no type arguments.

```typescript
function keep<T>(value: T): T { return value; }
let amount = await Promise.resolve(40).then<number>(keep);
let fee = await Promise.reject("missing").catch<number>(() => 2);
let answer = amount + fee;
```

Scheduler-enabled contexts support `async` arrows, `await`, `Promise.resolve`,
`reject`, `all`, `allSettled`, `race` and `any`, plus `then`, `catch` and
`finally`. A check on `status` narrows each `allSettled` item to its
fulfilled value or rejection reason. An async handle is consumed once. An aggregate can use the same
handle in more than one position and consumes it once. `Promise.race([])`
fails immediately to avoid an unfinishable task. See [task ownership and
limits](advanced/tasks.md).

## Collections

`.length` and `.length()` both give a vector or list element count and a
string's UTF-8 byte length. String indexing and bracket slices use byte
offsets. Use `for...of` to visit complete UTF-8 characters.

### Array methods

Vectors and lists share these methods.

| Operation | Behavior |
|---|---|
| `map`, `filter`, `forEach`, `some`, `every` | Run callbacks on a snapshot. Callbacks may request the index and the snapshot after the element. |
| `reduce`, `reduceRight` | Pass the accumulator first. Supply an initial value for an empty input. |
| `find`, `findLast`, `findIndex`, `findLastIndex` | Search in the indicated direction. A miss returns `null` for a value or `-1` for an index. |
| `includes`, `indexOf`, `lastIndexOf` | Search from an optional start index. The index methods use strict equality. `includes` also recognizes NaN. |
| `at`, `slice`, `join` | `at(-1)` selects the last item. Slice ends are exclusive. Bracket slices allow open and negative bounds. |
| `flat(depth)`, `flatMap(fn)`, `concat` | Flatten one level by default. `flatMap` maps and flattens one level. `concat` accepts both elements and sequences. |
| `keys`, `values`, `entries` | Return materialized sequences of indices, elements or index/value pairs. |
| `toReversed`, `sort`, `toSorted` | Return a new sequence. Sorting is stable, including when using `sort(items, compare)`. |

Default sorting orders numbers numerically and strings by UTF-8 bytes.
Numeric NaNs sort last. A custom comparator receives two elements and
must return a finite number. Negative places the first earlier, zero
preserves the input order, and positive places the second earlier.
Toad's `sort` leaves its input intact.

```javascript
let xs: number[] = [1, 2, 3, 4];
let answer = xs.filter(n => n % 2 === 0).map(n => n * 7).reduce((s,n) => s+n, 0);
```

### Array and Object helpers

`Array.isArray` accepts lists and vectors. `Array.of` constructs a sequence
from its arguments. `Array.from(iterable, mapper?)` can consume a generator,
a string, a map or a sequence. The mapper may request the index.
`Object.keys`, `Object.values` and `Object.entries` materialize a snapshot.
`Object.hasOwn(record, key)` checks presence even when a stored value is
`null`. `Object.fromEntries` requires two-element entries and keeps the
last value for a repeated key. Map iteration order is unspecified.

```javascript
let prices = Object.fromEntries([["book", 40], ["pen", 2]]);
let rows = Array.from(Object.entries(prices), pair => pair[1]);
let ordered = rows.toSorted((a, b) => a - b);
let answer = (ordered.at(0) ?? 0) + (ordered.at(-1) ?? 0);
```

`Array.of<T>` checks each argument, including spread values.
`Array.from<T>` checks elements while consuming the input. With a mapper,
`Array.from<T, U>` checks each input against `T` and its result against `U`.
Use `map<U>` or `flatMap<U>` for output elements and `reduce<U>` or
`reduceRight<U>` for an accumulator with an initial value. A failed
check stops iteration before the next callback.

```typescript
let prices = Array.of<number>(20, 1);
let amounts = Array.from<number, number>(prices, n => 2 * n);
let answer = amounts.map<number>(n => n).reduce<number>((s, n) => s + n, 0);
```

### Vector Operations

```javascript
var v = [10, 20, 30, 40, 50];

// Indexing (0-based)
v[0]       // 10
v[4]       // 50

// Slicing (exclusive end)
v[1..4]    // [20, 30, 40]
v[0..2]    // [10, 20]

// Length
len(v)     // 5
v.length() // 5 (dot-style)

// Aggregation
sum(v)     // 150
avg(v)     // 30
min(v)     // 10
max(v)     // 50

// Dot-style (equivalent)
v.sum()    // 150
v.avg()    // 30
v.min()    // 10
v.max()    // 50

// Mutating operations
v.push(60);        // v = [10, 20, 30, 40, 50, 60]
var last = v.pop(); // last = 60, v = [10, 20, 30, 40, 50]

// Sorting
var sorted = sort(v);  // Returns sorted copy
v.sort();              // Returns sorted copy

// Search
v.indexOf(30);         // 2
vector_find_value(v, 30);     // 2 (first occurrence)
vector_find_all(v, 30);       // [2] (all occurrences)

// Reverse
v.reverse();           // Returns reversed copy
```

### Vector Arithmetic

Element-wise operations with scalar broadcasting:

```javascript
[1, 2, 3] + [4, 5, 6]  // [5, 7, 9]
[1, 2, 3] * 10          // [10, 20, 30]
[10, 20] - [3, 4]       // [7, 16]
[2, 4, 6] / 2           // [1, 2, 3]
```

### String Operations

```javascript
var s = "Hello World";

// Case conversion
s.lower()              // "hello world"
s.upper()              // "HELLO WORLD"

// Trimming
"  hello  ".trim()     // "hello"
"  hello".ltrim()      // "hello"
"hello  ".rtrim()      // "hello"

// Searching
s.contains("World")    // 1 (true)
s.indexOf("World")     // 6
s.starts_with("Hello") // 1 (true)
s.ends_with("World")   // 1 (true)

// Substring
s.substr(0, 5)         // "Hello"
s[0..5]                // "Hello" (slicing)

// Replacement
s.replace("World", "Toad")  // "Hello Toad"

// Length
s.length()             // 11
len(s)                 // 11

// Reverse
s.reverse()            // "dlroW olleH"

// Split
"a,b,c".split(",")     // ["a", "b", "c"] (returns vector)
```

### Map Operations

```javascript
var m = map{name: "Alice", age: 30, city: "NYC"};

// Access
m.name                 // "Alice"
m["age"]               // 30

// Check existence
m.has("city")          // 1 (true)
m.has("country")       // 0 (false)

// Get keys
m.keys()               // ["name", "age", "city"]

// Size
m.size()               // 3

// Delete
m.delete("city");      // Removes "city" key
```

Current contract:

- `m.name` and `m["name"]` both read the same key.
- A missing map key evaluates to `null`. Use `m.has(key)` to distinguish it from an explicit null value.
- `m.keys()` and `m.values()` return lists. Nonempty maps are truthy.
- `for (k in m)` iterates keys. `for (let v of m)` iterates values.

### List Operations

```javascript
var lst = list("hello", 42, [1, 2, 3]);

// Indexing
lst[0]                 // "hello"
lst[1]                 // 42
lst[2]                 // [1, 2, 3]

// Length
len(lst)               // 3
lst.length()           // 3
lst.push("last")       // 4
lst.pop()              // "last"
```

Current contract:

- `list` is heterogeneous storage; it is not the default numeric pipeline container.
- `lst[i]` returns the original value shape at that index. The collection is evaluated before the index expression.
- `lst.push(value)` appends to the variable after evaluating the argument and returns the new length. `lst.pop()` removes and returns the last item of a non-empty list. Writes to a constant list binding throw an error.
- `for (item in lst)` visits the items present when the loop starts. Appending to `lst` during the loop does not extend the iteration.
- A nonempty list is truthy.

### Container Contract

Toad currently has three different collection roles:

- `vector`: dense numeric data. Use it for math, slicing, TA, and time-series work.
- `map`: named fields and records. Missing keys yield `null`.
- `list`: heterogeneous transport. Use it when values are mixed-type or when APIs return keys/values.

Indexing and slicing rules:

- `vector[i]` returns a number and throws on out-of-bounds access.
- `vector[a..b]` returns a sliced vector with exclusive end.
- `map[key]` requires a string key and returns the stored value, or `null` when absent.
- `list[i]` returns the stored value and throws on out-of-bounds access.

Truthiness rules:

- In script conditions, numbers use numeric truth, strings and bytes use `len > 0`, and containers are true when non-empty.
- `null` is false. Functions, classes, and instances are true.
- Host C APIs use the same broad truthiness model for exported `toad_value_t` values.

---

## Object-Oriented Programming

Toad supports class-based OOP with runtime class values:

```javascript
class Counter {
    value = 0;

    constructor(start) {
        this.value = start;
    }

    add(delta) {
        this.value = this.value + delta;
        return this.value;
    }

    static zero() {
        return Counter(0);
    }
}

var c = Counter(40);
var result = c.add(2);      // 42
```

`class` and `interface` are bare declarations, not `var` / `let` declarations. Classes are first-class values. Assigning `Alias = Counter` creates another reference to the same class object, so static fields are shared and `Alias(...)`, `new Alias(...)`, and `instanceof Alias` use the alias value.

Inheritance uses `extends`, `super(...)`, and `super.method(...)`:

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

Abstract classes are supported:

```javascript
abstract class Shape {
    abstract area();
}

class Square extends Shape {
    constructor(size) { this.size = size; }
    area() { return this.size * this.size; }
}
```

A constructor parameter prefixed with `public`, `protected`, `private`
or `readonly` declares a property. Assignments run after a leading
`super(...)` call. A readonly class field can be initialized through
`this` in its declaring constructor. The public instance shape required
by a local `implements` clause is checked after construction. Static
requirements are checked on the class. Interface overloads can declare
more than one signature for a public method.

```javascript
interface Cell<T> { readonly value: T }
class Price implements Cell<number> {
    constructor(public readonly value: number, private fee: number = 2) {}
    total(): number { return this.value + this.fee; }
}
let answer = new Price(40).total();
```

A class may implement several interfaces. Interfaces can inherit from other interfaces.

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

Interfaces may also require static methods. The implementing class may provide the static method directly or inherit it from a parent class.

Class bodies may declare instance and static fields. A field without an initializer starts as `null`. Access defaults to `public`; `protected` permits the declaring class and subclasses; `private` permits only the declaring class.

```javascript
class Counter {
    private value = 0;
    protected static seed = 10;

    add(delta) {
        this.value = this.value + delta;
        return this.value;
    }

    static base() {
        return Counter.seed;
    }
}
```

The legacy `_` prefix privacy convention remains active for dynamically created fields and methods. Class methods may access their own `_field` or `_method`, including private static members through the class name or an alias that points to the same class. External access such as `obj._value`, `obj._value()`, `Class._value`, or `Class._value()` is rejected at runtime.

Method calls resolve overloads by arity and runtime argument types,
including class and interface identities. An exact `int64` signature wins
over `number` for an integer. Default, optional and rest parameters are
considered when no fixed signature matches. These rules apply to direct
instance, static and `super.method(...)` calls.

```javascript
class Counter {
    value() { return 1; }
    value(x) { return x + 1; }
    value(x, y) { return x + y + 1; }
}

var c = Counter();
var total = c.value() + c.value(10) + c.value(10, 20); // 43
```

### Generic classes and methods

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

The constructor can infer the type arguments in `new Cell(42)`. A mutable
numeric value widens to `number`. Use `new Cell<int64>(42)` for an exact
integer contract. A class parameter without a constraint, default or
inference source requires an explicit argument. Mutable instances of the same class use
invariant type arguments.

Each instance keeps its own contracts for fields, methods and interfaces.
A derived class can rename or reorder the arguments supplied to a base
class. An instance or static method, an abstract method and an interface
method can each declare type parameters. A static member cannot refer to
the enclosing class's type parameters. Constructors use the class
parameters. Accessors cannot declare their own.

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

Generic methods and callable types bind their own type parameters by
position. Here `P` implements `K`. The implementation must accept every
type allowed by the declaration. Calls through a declared signature use
its defaults, even if the implementation chose different defaults.

### Instance field initialization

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

The runtime first copies the ordinary field defaults. It then evaluates
fields that reference `this` or `super`, arrow fields, and generic instance
initializers for each new object, in declaration order from base to derived
class. This happens before the constructor body and parameter property
assignments. An escaped arrow keeps its original receiver.

### Computed properties

Declare a getter with no parameters and a setter with one required
parameter. A getter must return a value on every normal path. A setter
may return without a value. If its parameter has no annotation, it
inherits the paired getter's declared result type.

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

The result is `42`. Plain assignment calls only the setter. A compound
update reads once and writes once. Conditional updates skip the right
side and the setter when no write is needed. Bracket access, `static`,
`super` and access modifiers use the same rules. A getter alone makes a
property read-only. A setter alone makes it write-only. Methods named
`get()` or `set(x)` remain ordinary calls.

A structural check compares public signatures without invoking user code.
The runtime checks the value returned by an unannotated getter against
the declared interface on read. A class can also provide a stored field
for a matching interface property.

### Class dispatch

- Overloads can use arity, scalar types and declared classes or interfaces.
- Assignments can follow nested writable member and index paths. An arbitrary
  temporary expression cannot serve as the root binding for a write.
- The AST evaluator resolves the current instance or class and validates
  field types before committing a replacement.

---

## Modules and Imports

### Loading Modules

```javascript
import("ta");
import("ts");
import("net");
import("fin");
```

### Module Namespaces

Call a plugin function using its registered namespace.

```javascript
import("ta");
let averages = ta.sma([10, 12, 14, 16], 3);
print(averages[3]); // 14
```

### Script Module Exports

Script imports now support an explicit export surface:

```javascript
// math_utils.toad
function add1(x) { return x + 1; };
export("add1");
export("answer", 41);

// main.toad
var mod = import("./math_utils.toad");
var f = mod.add1;
var result = f(4) + mod.answer;   // 46
```

Current contract:

- `import("./file.toad")` executes the script once.
- Script import paths must end with the case-sensitive `.toad` suffix. Rename
  legacy `.tbs` files and update their import paths; `.tbs` and `.ts` are no
  longer recognized as Toad source extensions.
- If the script calls `export(...)`, `import()` returns a `map` of exported names.
- Re-importing the same resolved script path uses the cached module result and does not re-execute the file.
- Scripts that rely on global side effects still work, but new scripts should prefer explicit exports.

### Named and default imports

```javascript
// rates.toad
let fee = 2;
export function total(n: number): number { return n + fee; }
export {fee as base};
export default function current() { return fee; }
```

```javascript
// main.toad
import current, {total as addFee, base} from "./rates.toad";
import * as rates from "./rates.toad";
let answer = addFee(40);
```

Static import syntax loads an isolated script module. Named exports must
exist before the importer binds any requested name. Values are published
as snapshots. Exported functions keep access to private module state.
The loader caches successful canonical paths, rejects import cycles, and
allows a corrected failed module to be imported later.

### Isolated Script Modules

When you want module exports without global leakage, use `import_module()`:

```javascript
// scoped_math.toad
shared = 99;
secret = 5;
function add_secret(x) { return x + secret; };
export("add_secret");
export("shared");

// caller.toad
shared = 7;
var mod = import_module("./scoped_math.toad");
var out = mod.add_secret(3);   // 8
var keep = shared;             // still 7
```

Current contract:

- `import_module("./file.toad")` only accepts script paths.
- Module script paths must end with `.toad`.
- The imported script runs against an isolated variable snapshot, not the caller's global scope.
- Explicit exports remain available through the returned `map`.
- Re-importing the same resolved script path reuses the cached isolated module result.
- Use plain `import()` only when shared global side effects are required.

### Built-in Functions (No Import Needed)

These are globally available:

```javascript
// Math
sin(x), cos(x), sqrt(x), abs(x), log(x)

// String
lower(s), upper(s), trim(s), substr(s, start, len)

// Vector
sum(v), avg(v), min(v), max(v), len(v)

// File I/O
read_file(path), write_file(path, content), copy_file(src, dst)
file_exists(path), file_size(path)
file_truncate(path, length)
listdir(path), glob(pattern), mkdir_recursive(path), rmdir_recursive(path)

// Date/Time
now(), date(str), date_utc(str)
format_date(timestamp), format_date_utc(timestamp)

// Platform
os_name(), pid(), uptime_ms(), monotonic_ms()
```

File and path built-ins use Salts `turbo_fs`. Date formatting and local/UTC
time conversion use Salts platform datetime helpers. Native temporal values
are available through `datetime.parse()`, `date.parse()`, `time.parse()`, and
`duration.parse()`.

### Importing Scripts

Load other Toad files:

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

## Advanced Features

### Member Call Dispatch

Dot-style method calls are transformed internally:

```javascript
// User writes:
prices.sma(20)

// Internally transformed to:
sma(prices, 20)
```

This works for:
- **Vectors**: `v.sum()`, `v.avg()`, `v.push(x)`
- **Strings**: `s.upper()`, `s.trim()`, `s.substr(0, 5)`
- **Maps**: `m.keys()`, `m.has(key)`, `m.delete(key)`
- **Module functions**: `prices.sma(20)` → `ta.sma(prices, 20)`

### Template Strings

```javascript
var name = "Alice";
var age = 30;
var message = `Hello, ${name}! You are ${age} years old.`;
```

### Mustache Template Rendering

Use `template_render(template, data [, partials])` when the template text should
be driven by map/list/vector data instead of direct expression interpolation.
`mustache_render` is an alias.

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

Maps support dotted lookup (`{{user.city}}`), lists and vectors support sections,
and missing values render as empty text. A third `partials` map supplies
`{{>name}}` templates, including dotted partial names such as `{{>layout.item}}`.
Function values in the data map are Mustache lambdas: they receive the raw
section body and return template text that is rendered in the current context.

### Generating a range

```javascript
function* range(end: number) {
    for (let i = 0; i < end; ++i) yield i;
}
let numbers = Array.from(range(10)); // [0, 1, 2, ..., 9]
```

---

## Error Handling

### Try-Catch

```javascript
try {
    var result = risky_operation();
    if (result < 0) {
        throw "Negative result not allowed";
    }
} catch (error) {
    print("Error: " + error);
}
```

A `try` requires `catch`, `finally` or both. The catch binding is optional.
A `finally` runs as control leaves the protected block through normal
completion, a script exception, `return`, `break` or `continue`. An abrupt
completion inside `finally` supersedes the pending one. A host interruption
or exhausted runtime budget aborts execution.

### Assertions

`assert(condition, message?)` uses the same truth test as `if`. A false
condition stops the current run and exposes the optional string message
in the host error. Use `throw` for a catchable application error.

```javascript
function divide(a, b) {
    assert(b != 0, "Division by zero");
    return a / b;
}

divide(10, 0);  // Aborts with message: "Division by zero"
```

---

## Safety and Limits

The default Script context uses a recursion limit of 100 and initializes
the node and loop counters with `UINT32_MAX` limits. A raw `toad_env_init`
environment starts with 100 calls, 100,000 nodes and 10,000 loop iterations.
Explicit CFlow kernels have independent node counters and inherit the
caller's interruption callback.

Use `toad_script_set_interrupt` for cooperative cancellation and
`toad_script_set_memory_policy` for retained memory budgets. Host instance
and call options provide separate execution limits. The context is opaque
to public C callers. See [memory policy and ownership](advanced/memory-policy.md)
for what the counters cover and when to recreate an exhausted context.

## Comments

```javascript
// Single-line comment

/*
 * Multi-line comment
 * Can span multiple lines
 */

var x = 10;  // Inline comment
```

---

## Semicolons

Semicolons are **optional** in most cases:

```javascript
// With semicolons
var x = 10;
var y = 20;

// Without semicolons (also valid)
var x = 10
var y = 20

// After blocks, semicolons are optional
function test() {
    return 42;
}  // No semicolon needed
```

---

## Best Practices

### 1. Use Descriptive Names

```javascript
// Good
var closing_prices = [100, 102, 104];
var moving_average = ta.sma(closing_prices, 20);

// Bad
var x = [100, 102, 104];
var y = ta.sma(x, 20);
```

### 2. Prefer Dot-Style for Readability

```javascript
// Good
var total = prices.sum();
var average = prices.avg();

// Also fine
var total = sum(prices);
var average = avg(prices);
```

### 3. Use Pipe Operator for Chains

```javascript
// Good
var result = data
    |> filter(x => x > 0)
    |> map(x => x * 2)
    |> sum();

// Harder to read
var result = sum(map(filter(data, x => x > 0), x => x * 2));
```

### 3.1 Vector Pipeline Primitives

Toad now ships a small, explicit pipeline core for numeric vectors:

```javascript
var cleaned = [1, -2, 3, 0]
    |> filter(x => x > 0)
    |> map(x => x * 10);

var total = [1, 2, 3, 4] |> reduce(0, (acc, x) => acc + x);
var head = take([5, 6, 7], 2);      // [5, 6]
var tail = drop([5, 6, 7], 1);      // [6, 7]
var prev = lag([10, 20, 30], 1, -1); // [-1, 10, 20]
```

- `map(vector, fn)` returns a new numeric `vector`.
- `filter(vector, fn)` keeps items whose predicate result is non-zero.
- `reduce(vector, init, fn)` folds left and returns the accumulator.
- `take(vector, n)` and `drop(vector, n)` slice by count.
- `lag(vector, shift, fill=0)` shifts right and fills the front.
- In pipe form, the left side becomes the first argument: `data |> map(f)` means `map(data, f)`.
- This first cut is intentionally `vector`-only. Generic `list` and `map` pipeline semantics are not defined yet.
- Because `map` is also the record-literal keyword, the parser has a dedicated function-call path for `map(...)` and `.map(...)`.

### 3.2 Java Stream-Style Chains

`stream.*` is a Toad language facade. Supported pipelines execute eagerly
through **CMeta and CFlow**, with AST kernels for numeric callbacks and typed
adapters for text. An unsupported stream method raises a runtime error unless
the source provider supplies that method.

```javascript
var total = stream.of([1, -2, 3])
    .filter(x => x > 0)
    .map(x => x * 10)
    .reduce(0, (acc, x) => acc + x);

var values = list(1, 2, 3);
var doubled = stream.of(values)
    .map(x => x * 2)
    .toVector();

// Read the text once and count the lines through CFlow.
var line_count = stream.text(io.read_file("data.txt"))
    .lines()
    .count();
```

- The core factories currently registered are `stream.of(x)` and
  `stream.text(text)`.
- Numeric vector literals, bound vectors, and homogeneous number/int64 lists
  can enter the CFlow path.
- On admitted numeric sources, `filter`, `map`, numeric-literal seeded
  `reduce`, `count`, `collect`, `toList`, and `toVector` are CFlow-backed.
- The built-in pipelines reject capturing or effectful lambdas, dynamic reduce
  seeds, heterogeneous lists, map/object streams, and `forEach`.
- Admitted numeric `map` and `filter` expressions can produce a materialized
  stream that a later statement or a script function can consume.
- `stream.text(...).lines().count/collect/toList` and
  `stream.text(...).split(sep).count/collect/toList` use a typed synchronous
  CFlow Plan while preserving eager text evaluation. `collect/toList` copy
  borrowed CFlow slices into Toad-owned strings before source cleanup.
  `split` preserves byte-oriented empty-separator behavior and leading,
  trailing, or adjacent empty tokens; source and separator expressions are each
  evaluated once.
- The exact capture-free MAP `line => line.length()` is CFlow-backed for
  `.lines().map(...).toVector/toList/collect` through the explicit typed
  `LineSlice -> double` adapter ABI.
- The exact capture-free FILTER `line => line.length() > 0` is CFlow-backed
  for `.lines().filter(...).count/collect/toList`. Its logical callable is
  `LineSlice -> bool`, while FILTER preserves `LineSlice` as the stream
  element type.
- Other string MAP/FILTER forms and standalone `.lines()` / `.split(...)`
  calls are outside built-in CFlow admission.
- Older documentation listed `stream.lines(path)`, `stream.csv(...)`,
  `stream.json(...)`, and `stream.xml(...)` as core factories. The current
  core registers the factories listed above.
- Provider-backed streams may dispatch members through
  `stream.<source_kind>.<method>` when a provider registers that function.

See **[stream.* → CFlow Migration Matrix](stream-cflow-migration.md)** for the
source/operator/terminal ownership matrix and Phase 2/3 migration rules.

### 4. Handle Errors Explicitly

```javascript
// Good
try {
    var data = read_file("data.txt");
    process(data);
} catch (e) {
    print("Failed to read file: " + e);
}

// Risky
var data = read_file("data.txt");  // May fail silently
```

---

## Next Steps

- **[API Reference](api/api-reference.md)** - Complete function reference
- **[Plugin Development](PLUGIN_SYSTEM.md)** - Extend Toad with C/C++
- **[Module Documentation](modules/)** - Domain-specific guides

---

**Happy scripting!**
