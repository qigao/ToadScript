# Toad

**Toad is an embeddable scripting engine with TypeScript-like syntax and a native AST interpreter.**

Use [checked types](language-guide.md#type-annotations-and-inference), collection methods,
[generators](language-guide.md#synchronous-generators) and managed async tasks in
embedded applications. Hosts can reuse a validated program for changing
inputs. See [program lifetimes](ARCHITECTURE.md#choosing-a-program-lifetime)
for the available execution paths.

The language implements a TypeScript-like subset for embedded automation, data transformation, analysis and host extensions.

---

## 🚀 Quick Links

### For Users
- **[Getting Started](getting-started.md)** - 5-minute tutorial to write your first script
- **[Language Guide](language-guide.md)** - Complete syntax reference and language features
- **[API Reference](api/api-reference.md)** - Built-in functions and standard library

### For Developers
- **[Plugin Development](PLUGIN_SYSTEM.md)** - Extend Toad with C/C++ plugins
- **[Native Module Example](../examples/native_modules/README.md)** - Compose C/C++ CMeta plugins in a closed Host module
- **[Module Documentation](modules/)** - Domain-specific module guides
- **[Architecture](advanced/architecture.md)** - Internal design and implementation
- **[Worker parallel execution](advanced/workers.md)** - Worker functions, handles, and Task integration
- [Grammar and semantics](grammar.md)

### Quick Reference
- **[Math Cheatsheet](api/math_cheatsheet.md)** - Mathematical functions
- **[Vector Operations](api/vec_cheatsheet.md)** - Vector/array operations
- **[Technical Analysis](api/ta_fin_cheatsheet.md)** - TA indicators and finance functions

---

## ✨ Key Features

### Modern Language Design
- **TypeScript/JavaScript-like syntax** for familiar embedded scripting
- **Gradual typing** with annotations, inference and runtime type checks
- **Arrow functions** and closures: `(x) => x * 2`
- **Destructuring assignment**: `let [a, b] = [10, 20]`
- **Pipe operator**: `data |> filter(x => x > 0) |> sum()`
- **Optional chaining**: `user?.address?.city`
- **OOP support**: `class`, `interface`, `extends`, `implements`, `super`

### Rich Data Types
- **Numbers**: 64-bit floating point
- **Strings**: UTF-8 with template literals
- **Vectors**: Efficient numeric arrays
- **Objects**: Plain records returned by parser/data binding APIs
- **Maps**: Hash-based key-value stores
- **Lists**: Heterogeneous collections

### Built-in Libraries
- **Math & matrix**: Scalar math, statistics, dense matrix helpers, linear algebra
- **String**: UTF-8 text operations, parsing, formatting, templates
- **Time series / TA / finance**: Rolling windows, indicators, risk metrics, portfolio helpers
- **File I/O**: Read/write files, directory operations
- **Date/Time**: Parsing, formatting, timestamps

### Extensible Architecture
- **Plugin system**: Load C/C++ DLLs dynamically via `import("plugin_name")`
- **Module-based**: Clean namespace separation (`ts.*`, `ta.*`, `strategy.*`)
- Compile once and execute with the current context bindings via `toad_script_exec`.
- `toad_script_run` and the cached `toad_script_run_jit` use the same AST evaluator.
- The numeric compiler emits standalone C functions for WebAssembly.
- **Typed host API**: Bind scalars, strings and vectors and register native callbacks

---

## 📦 Installation

The source build uses Slate and Ninja with the pinned native SDKs and
vcpkg-cache triplet. Restore the selected dependencies and set their paths
in `.env` as described in the [repository build instructions](../README.md#build-and-test).

---

## 🎯 Quick Example

```javascript
import("ta");

var close = [100, 101, 102, 101, 103, 105, 104, 106, 108, 107,
             109, 111, 110, 112, 114, 113, 115, 117, 116, 118];

// Calculate technical indicators
var sma20 = ta.sma(close, 20);
var rsi14 = ta.rsi(close, 14);

// Generate signals
var latest_rsi = rsi14[len(rsi14) - 1];
var signal = (latest_rsi < 30) ? "BUY" : (latest_rsi > 70) ? "SELL" : "HOLD";

print("Signal: " + signal);
```

---

## 🌍 Language Support

- **English**: Primary documentation (this directory)
- **中文**: [Chinese translation](zh/README.md)

---

## 📚 Module Ecosystem

The [module manifest](../modules/module.json) selects the native extensions built in this repository.

| Module | Description | Documentation |
|--------|-------------|---------------|
| `ta` | Technical analysis indicators (`ta.*`) | [TA/finance cheatsheet](api/ta_fin_cheatsheet.md) |
| `fin` | Risk metrics and strategy helpers (`strategy.*`) | [TA/finance cheatsheet](api/ta_fin_cheatsheet.md) |
| `ts` | Time-series helpers (`ts.*`) | [module source](../modules/fin/src/mod_timeseries.c) |
| built-in vectors | Vector operations; no import required | [vector cheatsheet](api/vec_cheatsheet.md) |
| `net` | HTTP/1, HTTP/2 and WebSocket clients | [task/network guide](advanced/tasks.md) |

---

## 🛠️ Development

### Project Structure
```
Toad/
├── engine/          # Core parser, interpreter, built-in modules
├── script/          # Host API, AST plans, tasks and workers
├── modules/         # Native plugin modules
├── examples/        # Scripts and native examples
└── docs/            # Documentation
```

See [the native tests](../script/test/README.md) for validation and benchmark commands.
First-party code uses the [Apache License 2.0](../LICENSE). See [third-party notices](../THIRD_PARTY_NOTICES.md) for bundled components.
