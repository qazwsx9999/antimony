# Changelog

All notable changes to **Antimony (`sbc`)** are documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.1.0/), and this project adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

## [1.3.0] - 2026-11-29

Full **3-OS parity** (**Windows x64**, **Linux x64**, and **macOS arm64 / x64**) across all 25 standard library modules and the complete built-in toolchain.

### macOS arm64 & x64 Support
- Added `macos-arm64` (`arm64-apple-darwin`) and `macos-x64` (`x86_64-apple-darwin`) Mach-O LLVM targets, `_macos.sb` PAL resolution, `_NSGetExecutablePath` self-path lookup, and Apple Clang linking.
- Implemented all 10 Darwin PAL shims (`std/pal/*_macos.sb`) against `/usr/lib/libSystem.B.dylib`: heap/memory, math, `CLOCK_MONOTONIC` (6) timers, `arc4random_buf` CSPRNG, arm64-safe file I/O (`fchmod` + `__error`), 64-bit Darwin `dirent` filesystem iteration, `_NSGetArgc`/`_NSGetArgv` OS helpers, pthreads (with 256-byte `RwLock` storage for 200-byte Darwin `pthread_rwlock_t`), POSIX `fork`/`execv`/`pipe` processes, and BSD sockets (`sin_len`, `SO_NOSIGPIPE`, BSD `addrinfo` & `errno`).

### CI, Releases & Verification
- Added `phase38_macos_arm64_x64` (**201 passing tests**) cross-compiling `examples/sbhttpd.sb` (`arm64-apple-darwin`) and `examples/sbwc.sb` (`x86_64-apple-darwin`) to verified 64-bit Mach-O object files (`CF FA ED FE`).
- Added native `build-and-test-macos` (`macos-latest` arm64) CI job and `release-macos-arm64` (`antimony-v1.3.0-macos-arm64.tar.gz` + `.sha256`) alongside Windows x64 and Linux x64 release archives.

## [1.2.0] - 2026-11-29

Complete developer tooling suite built directly into `sbc` (zero external dependencies) for Windows x64 and Linux x64.

### Built-in Language Server (`sbc lsp`) & VS Code v0.3.0
- Added native LSP 3.17 (JSON-RPC 2.0 over binary stdio) server in `src/lsp.c` with recoverable `setjmp`/`longjmp` compiler error handling.
- Provides live diagnostics, cross-file Go to Definition (including `std/` modules and `import` paths), Hover signatures/struct fields/enum variants, Document Outline Symbols, context-aware Completion (with `.`-triggered methods), and Document Formatting.
- Upgraded VS Code extension (`editors/vscode/`) to **v0.3.0** with a zero-dependency built-in LSP client talking directly to `sbc lsp`.

### Project Manifest (`sb.toml`), `sbc init` & Multi-File `sbc test`
- Added `sb.toml` manifest support (`[package]`, `[paths]`, `[dependencies]`) with nearest-ancestor discovery across `build`, `run`, `check`, `test`, `fmt`, `doc`, and `sbc lsp`.
- Added `sbc init [name]` project scaffolding (`sb.toml`, `src/main.sb`, `tests/main_test.sb`, `.gitignore`).
- Added argument-free project commands (`sbc build`, `sbc run`, `sbc check`, `sbc fmt`, `sbc test`) and directory/project-wide `*_test.sb` discovery with aggregate pass/fail summaries.

### Built-in Documentation Generator (`sbc doc`)
- Added AST-backed API documentation generator (`src/doc.c`) extracting `pub` declarations, grouped struct/enum methods, and leading `//` doc comments.
- Emits offline dark/light-aware HTML documentation sites with instant client-side symbol search (`--format html`) or GitHub-Flavored Markdown (`--format md`).

### Verification
- Expanded automated test suite (`tests/run_tests.ps1`) to **200 passing tests**, plus cross-platform Node.js LSP integration tests (`tests/test_lsp.js`) and Linux CI verification of `sbc lsp`, `sbc init`, `sb.toml`, and `sbc doc`.

## [1.1.0] - 2026-11-28

Full dual-platform release with **100% parity across all 25 standard library modules** on both **Windows x64** and **Linux x64**.

### Cross-Platform Compiler & Build System
- Added native **Linux x64** target (`--target linux-x64`, System V AMD64 LLVM IR + POSIX `write`/`_exit`/`dlopen`/`dlsym` + `-ldl -lm -lpthread`), POSIX `Makefile`, and direct cross-compilation of Windows PE32+ `.exe` binaries from Linux.
- Added Go-style OS-aware module resolution (`std/pal/*` automatically resolves `*_windows.sb` or `*_linux.sb` for the active target) and `sbc check --target windows-x64|linux-x64`.

### Complete 25/25 Cross-Platform Standard Library (`std/pal/`)
- **Core, Memory, Math, Time, Rand & Strings:** Cross-platform `std/mem.sb` (`calloc`/`malloc`/`realloc`), pure-Antimony `cstr_len`/`cstr_eq` in `std/str.sb`, `libm.so.6` + IEEE-754 `is_nan`/`is_finite` in `std/math.sb`, `CLOCK_MONOTONIC`/`nanosleep` + overflow-safe `elapsed_us` in `std/time.sb`, and `getrandom(2)` CSPRNG in `std/rand.sb`.
- **I/O, Buffered I/O, Filesystem & OS:** Cross-platform `std/io.sb` (POSIX fds + `EINTR` retry), `std/bufio.sb`, `std/fs.sb` (`opendir`/`readdir` directory iteration + file copy), and `std/os.sb` (`/proc/self/cmdline` argv, `getenv`, `getcwd`).
- **Concurrency, Processes & Networking:** Cross-platform `std/thread.sb` (`pthreads` + `pthread_mutex_t`/`pthread_rwlock_t`/`pthread_cond_t`), `std/process.sb` (`fork`/`execv`/`waitpid`/`pipe`/`dup2`/`kill`), `std/net.sb` (BSD sockets + `MSG_NOSIGNAL` + Linux `struct addrinfo`), and `std/http.sb`.

### Verification, CI & Releases
- Expanded `tests/linux_test.sb` to 10 unit tests covering all 25 `std/` modules; added `examples/sbwc.sb` and `examples/sbhttpd.sb` native Linux runs to GitHub Actions CI.
- Added `release-linux-x64` (`antimony-v1.1.0-linux-x64.tar.gz` + `.sha256`) alongside Windows x64 `.zip` in `.github/workflows/release.yml`.

## [1.0.0] - 2026-11-27

First stable core language and toolchain release for Windows x64.

### Language & Specification
- Finalized **Antimony Language Specification v1.0** (`docs/spec.md`) and full guided tutorial (`docs/tutorial.md`).
- Static typing with local forward-only type inference, untyped numeric constants, no implicit conversions (`T(x)`), and 6 operator precedence levels.
- Control flow: `if`/`else`, unified `loop` (infinite, conditional, half-open range `a..b [by s]` + `rev(...)`, collection iteration, restricted C-style), loop labels, exhaustive `match`, `defer`, and `?` error/option propagation.
- Type system: fixed arrays `[N]T`, bounds-checked slices `[]T` / `[]const T`, pointers `*T` / `*const T`, structs, methods with auto-ref/auto-deref, enums & tagged unions, transparent `type` aliases, first-class function pointers, stateless anonymous functions, and compile-time monomorphized generics `[T]` with recursive nested type-argument inference.
- Safety: unbounded definite-assignment analysis (no implicit zero-init), checked overflow & narrowing conversions in debug mode, explicit wrapping operators (`+%`, `-%`, `*%`), null checks in debug mode, and bounds checks in all modes.
- Multi-file `import` modules with opt-in `pub`/`priv` encapsulation, direct Windows DLL FFI (`extern`), and hardware atomic built-ins (`atomic_load`, `atomic_store`, `atomic_add`, `atomic_cas`).

### Dual-Backend Compiler (`sbc`)
- **Native x64 Backend:** Direct in-memory PE32+ executable emission with zero external dependencies (register allocation, AST function inlining, strength reduction, SSE2 XMM register-tree evaluation, SIB addressing, and range-loop bounds-check elimination).
- **Optimizing LLVM Backend (`--llvm` / `-O3` / `--emit-llvm`):** Direct AST-to-LLVM-IR emission with Rust-parity runtime performance on the cross-language benchmark suite (`benchmarks/`).
- **CLI Toolchain:** `sbc build`, `sbc run`, `sbc test` (automatic `fn test_*()` discovery + `--filter`), `sbc check [--lib]`, `sbc fmt` (canonical lossless 4-space formatter with `-w`, `--check`, `--stdin`), and `sbc --version`.
- Portable `build.bat` (auto-detects `gcc`, `clang`, MinGW-w64, MSYS2, or `%CC%`) and clean zero-warning C11 build under `-Wall -Wextra -Werror`.

### Standard Library (25 Modules)
- **Core & Memory:** `std/core.sb` (`Option[T]`, `Result[T, E]`, `Ordering`, `panic`, `assert`, `swap`), `std/mem.sb` (process heap, `alloc_typed`, `Arena`), `std/testing.sb`.
- **Collections & Algorithms:** `std/vec.sb` (`Vec[T]`), `std/map.sb` (`HashMap[K, V]`), `std/set.sb` (`HashSet[T]`), `std/deque.sb` (`Deque[T]`), `std/heap.sb` (`BinaryHeap[T]`, `MinHeap[T]`), `std/sort.sb`.
- **Text, Data & Crypto:** `std/str.sb` (`StringBuilder`, search, strict `Result` parsers), `std/encoding.sb` (RFC 4648 Hex & Base64), `std/hash.sb` (FNV-1a, IEEE CRC32, FIPS 180-4 SHA-256), `std/json.sb` (RFC 8259 arena-backed parser & serializer).
- **System, I/O & Networking:** `std/io.sb` (`File`, `IoError`, `SeekFrom`), `std/bufio.sb` (`BufReader`, `BufWriter`), `std/fs.sb` (filesystem + `fs_read_dir`), `std/path.sb`, `std/os.sb`, `std/time.sb` (`Stopwatch`), `std/rand.sb` (xoshiro256++ + Windows CSPRNG), `std/thread.sb` (`Thread`, `Mutex`, `RwLock`, `CondVar`, `AtomicI64`), `std/process.sb` (`Child`, `process_capture`), `std/net.sb` (Winsock2 TCP/UDP + DNS), `std/http.sb` (HTTP/1.1 client & server), `std/math.sb`.

### Examples, Editor & CI
- Flagship examples: `examples/demo.sb`, `examples/sbwc.sb` (CLI word-count & search utility), and `examples/sbhttpd.sb` (multithreaded HTTP/1.1 static-file & JSON API server).
- VS Code extension v0.2.0 (`editors/vscode/`) with syntax highlighting, live `sbc check --lib` diagnostics, `sbc fmt` document formatting, outline symbols, hover docs, snippets, and Build/Run/Test commands.
- GitHub Actions CI (`.github/workflows/ci.yml`), automated tag-based release workflow (`.github/workflows/release.yml`), 193 compiler/backend regression tests (`tests/run_tests.ps1`), and self-hosted stdlib test suite (`tests/stdlib_test.sb`).
