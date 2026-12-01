# Toad

Toad is an embeddable scripting engine for C/C++ applications. It uses
a TypeScript/JavaScript-like syntax and a shared MIR lowering pipeline for
interpreted and native-code execution.

The current practical focus is host-driven automation and data processing:

- math, statistics, vectors, tables, strings, files and date/time helpers;
- cooperative tasks and timers;
- HTTP/1, HTTP/2 and WebSocket clients;
- technical analysis, strategy, risk and time-series modules;
- structured-data mapping, cryptography, rules and OS integration;
- a C API for compiling scripts, binding host values and registering native
  functions.

Host modules can opt into `TOAD_SCRIPT_MODULE_EXPLICIT_CALLS` for an explicitly
admitted callable set without ambient I/O or imports. See the
[capability and concurrency contract](docs/ARCHITECTURE.md#host-capability-admission-and-concurrent-initialization).
Callbacks retain the permissions granted by the host; this option does not
provide process isolation.

Toad is not a TypeScript implementation or a security sandbox. Native
plugins execute with the host process's permissions, so only trusted scripts
and plugins should be loaded. Embedders can reject unapproved native plugin
names before DLL loading with `toad_script_init_with_plugin_authorizer()`; this
is admission control, not process isolation.

## Native naming

The native SDK is named Toad. Its public entry points are:

| Area | Header | C API | Slate target |
| --- | --- | --- | --- |
| Engine | `<toad/engine.h>` | `toad_*`, `TOAD_*` | `toad_engine` |
| Syntax | `<toad/grammar.h>` | `toad_parse*` | `toad_syntax` |
| Host | `<toad/script.h>` | `toad_script_*`, `TOAD_SCRIPT_*` | `toad_script` |
| Plugin producer | `<toad/plugin.h>` | `TOAD_PLUGIN_*` | `toad_plugin_abi` |

Run scripts with `toad --file hello.toad`. CMeta identities use
`toad.engine.*`, `toad.class.*` and `toad.dynamic.*`. The module contract
is `toad.module`. Hosts and plugins
using the former identities are incompatible with these names. Existing script
function names and optional `tbs_` plugin filenames are retained. Script files
now use `.toad`; rename existing files and update their import paths. The GitHub
repository address is unchanged. See the [migration details](docs/architecture/engine-layering.md).

## Upstream dependency versions

The build consumes separately published SaltsBase, CMeta, SaltsUtils, CNet,
and CHttp SDKs. Select exact releases in the parent environment or
local `.env` and restore them with `slate exec sync-deps` before configuring.
Use the same clean release checkout for `VCPKG_CACHE_REPOSITORY_ROOT` and
`VCPKG_CACHE_VERSION`. CI reads repository variables with the same names.

The release selectors follow [CHttp 0.1.0](https://github.com/qigao/chttp/releases/tag/v0.1.0),
the first stable release in its restarted version series:
[vcpkg-cache 0.1.3](https://github.com/qigao/vcpkg-cache/releases/tag/v0.1.3),
[SaltsBase 0.1.8](https://github.com/qigao/salts-base/releases/tag/v0.1.8),
[CMeta 0.1.7](https://github.com/qigao/cmeta/releases/tag/v0.1.7),
[SaltsUtils 0.1.4](https://github.com/qigao/salts-utils/releases/tag/v0.1.4),
[CNet 0.1.12](https://github.com/qigao/salts-cnet/releases/tag/v0.1.12).
`.env.example` documents the selectors and local toolchain inputs. These
version numbers alone do not establish a compatible binary SDK composition.

CMeta 0.1.7 now supplies the published binary composition for Base 0.1.8.
CHttp's producer used CMeta 0.1.6 built against the same Base; admission of the
explicitly selected patch upgrade follows CMeta's existing `SameMinorVersion`
contract. The restorer also enforces the selected CMeta release manifest's
exact Base dependency. The selected Windows LLVM-MinGW SDKs have been restored
from verified release assets, including CMeta 0.1.7 and CHttp 0.1.0.

CHttp 0.1.0 uses profile-specific TAR SDKs. `CHTTP_ROOT` selects its
installation and `SALTSCORE_ROOT` selects CNet. Toad uses DataBind from
SaltsUtils 0.1.4.

The restore entry point checks the selected GitHub release asset's size and
SHA-256 before extracting it. SaltsBase, CMeta and CHttp are also checked
against their public release manifests, including the selected platform,
version, producer evidence, digest and dependency constraints.
vcpkg-cache restoration uses the shared `resolve-release` operation to create
a literal URL/hash lock under `build/dependencies`, then `locked` to restore
it. Other SDKs and host generators use versioned destinations and receipts;
existing installations with different provenance fail instead of being replaced.
The restore tool records the resolved `SALTS_BASE_ROOT`, `CMETA_ROOT`,
`SALTS_UTILS_ROOT`, `SALTSCORE_ROOT`, `CHTTP_ROOT`,
`VCPKG_INSTALLED_DIR`, `TURBOSCRIPT_RE2C_ROOT` and `LEMON_ROOT`.

Third-party dependencies use the selected preinstalled vcpkg-cache triplet,
including MIR. Slate resolves these dependencies from the restored prefix and
fails when a required package is missing.
The shared NuGet feed is read-only; the local binary cache is writable.
Supply `GITHUB_TOKEN` in the parent environment for dependency restoration
or use the active `gh` login. Toad uses its own engine and MIR;
it does not use or link the SaltsUtils QuickJS/Lua adapters. Utils 0.1.4
leaves discovery of unrelated adapters to their consumers. JPEG/libyuv belong
to Base's Media target and are not loaded for Core-only consumers. GmSSL
belongs to CNet's TLS/crypto dependency contract. SDKs and native plugins must
be rebuilt together when their dependency ABI changes.

## Build and test

Copy `.env.example` to an ignored `.env` and set the machine paths. Preserve
existing credentials and unrelated settings. Supply `GITHUB_TOKEN` in the
parent environment for shared vcpkg-cache restoration and the read-only NuGet
binary cache. An active `gh` session can supply it as shown below.

### Build with Slate

Use Slate 0.1.19 or later and Ninja. External repositories,
published SDKs, vcpkg cache, and host tools are declared in
[slates/ExternalDeps.json](slates/ExternalDeps.json) and synced via `slate exec`
(defined in [slates/Tools.json](slates/Tools.json), without loading build
modules or probing compilers) before building, testing, and installing with
Slate. Slate reads the paths in your `.env` automatically (set
`TURBOSCRIPT_RE2C_ROOT` to the restored re2c root; keep `pkgconf` on `PATH` for
vcpkg package resolution).

For LLVM-MinGW, the PowerShell restore wrapper calls `slate exec sync-deps`
and exports the resulting paths into the current session.

```powershell
$env:GITHUB_TOKEN = gh auth token
./slates/scripts/restore-native-sdks.ps1 -Local -Clone -Rid windows-x64 -Profile windows-llvm-mingw-x64
slate doctor --preset release --compiler llvm-mingw
slate build --preset release --compiler llvm-mingw
slate run --preset release --compiler llvm-mingw --target toad -- --file "$PWD/examples/getting_started.toad"
slate test --preset tests --compiler llvm-mingw
slate test --preset benchmarks --compiler llvm-mingw --label benchmark
slate install --preset release --compiler llvm-mingw --components runtime,dev --prefix build/slate-stage
```

`slate exec sync-deps -- --local --rid RID --profile PROFILE` writes the
resolved paths to `build/native-sdk-environment.json`. For a persistent
configuration, copy the matching paths into `.env`.

Run `slate exec --list` to see all declared host tools, including `sync-deps`
(full sync of repos, SDKs, vcpkg cache, and host tools), `sync-repos` (verify or
`--clone` pinned external Git repos), `verify-deps` (validate
`slates/ExternalDeps.json` and optionally `--check-installed`), `test-sync-deps`
and `test-tools` (unit tests).

The [Slate project](slate.json) includes the Toad engine, CLI, MIR JIT,
native modules, examples and tests. Example and test-only targets are marked
`testOnly` so `slate install --preset release` exports a clean native SDK
layout (`bin/`, `plugins/`, `lib/`, `include/`, `share/Toad/`). Use the Slate
VS Code tree to select `release`, `debug`, or `tests`. For MSVC use
`release-msvc`, `debug-msvc`, or `tests-msvc` with the `TURBOSCRIPT_MSVC_*`
roots in your `.env`, and run MSVC benchmarks with
`slate test --preset benchmarks-msvc --label benchmark`.
[The environment example](.env.example) lists the fields. MSVC debug presets
emit symbols with optimization disabled and use the release CRT to match the
published SDKs.

### Consume an installed SDK with Slate

Install the complete release preset with `--components runtime,dev`. The
installed `share/Toad/module.json` describes the Toad targets and resolves
their dependency usage against the matching SaltsBase, CMeta and SaltsUtils
SDKs. Select the same OS, architecture and compiler ABI as the Toad SDK.
Set `SALTS_BASE_ROOT`, `CMETA_ROOT` and `SALTS_UTILS_ROOT` in the environment
or `.env`. For MSVC, use `TURBOSCRIPT_MSVC_SALTS_BASE_ROOT`,
`TURBOSCRIPT_MSVC_CMETA_ROOT` and `TURBOSCRIPT_MSVC_SALTS_UTILS_ROOT` for the
dependency paths. Add the applicable keys and library import to the consumer's
`slate.json`. The example places the SDK beside the consumer project.

```json
{
  "env": ["SALTS_BASE_ROOT", "CMETA_ROOT", "SALTS_UTILS_ROOT"],
  "libraries": ["../toad-sdk/share/Toad/module.json"]
}
```

Use `toad_script`, `toad_engine`, `toad_syntax` or `toad_plugin_abi` in
the consumer target's `deps`. The release manifest identifies the exact
dependency versions. See the [native module example](examples/native_modules/README.md).

Relink Windows LLVM-MinGW applications with the installed `toad_script`
import library so they load `toad_script.dll`.

### Plugins and release archives

Slate places native plugins in `plugins` beside `bin`. Toad uses that
executable-relative path for Slate builds. The loader regression suite
also checks the legacy executable directory, the explicit package root,
and rejection of the current working directory. DataBind fixture
generation and native execution tests run on native toolchains.

The release workflow uses Slate and Ninja directly for Windows LLVM-MinGW x64,
Linux Clang x64, macOS Clang arm64 and Android arm64-v8a. Native jobs build and
test the complete graph; Android jobs cross-build, install and check ELF
load-segment alignment. SDK archives (`.tar.gz`, packed via
`slate fs pack`) record their producer commit and dependency versions. The Toad
release series starts at [0.1.0](docs/releases/0.1.0.md).

Base owns native file/process/thread/time/UUID APIs, parsers and coroutine
execution. CMeta owns reflection, CFlow, CSTL and the plugin ABI. DataBind remains in
SaltsUtils; CNet supplies networking and TLS. Plugin macros remain
`CMETA_PLUGIN_*`, the query symbol is `cmeta_plugin_query`, and the public
plugin header is now `<cmeta/plugin.h>`. UUID values use Base's 16-byte
`uuid_t` array and are copied into expression values. Recompile C/C++ hosts
and native plugins against the new headers; script function names are retained.

Run a script with:

```text
toad --file hello.toad
```

See [Getting Started](docs/getting-started.md), the
[language guide](docs/language-guide.md), the
[C API](script/include/toad/script.h), and the
[plugin system](docs/PLUGIN_SYSTEM.md).
For application-defined native functions, see the
[CMeta C/C++ module example](examples/native_modules/README.md).

## License

Toad first-party code is licensed under the Apache License 2.0. See
[LICENSE](LICENSE). Bundled and vendored third-party components retain their
respective upstream licenses; see [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
