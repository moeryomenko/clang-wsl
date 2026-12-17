# Integration

## Compiler and SDK

The release baseline is LLVM/Clang 21.1.x with matching clang-tools-extra. The build also
supports LLVM/Clang 23.1.x with matching clang-tools-extra. For custom
toolchains, configure LLVM from the pinned 21.1.8 tree at commit
`2078da43e25a4623cab2d0d60decddf709aaea28`. Install the shared LLVM and Clang
libraries and build clang-tidy with plugin support and exported host symbols.

```sh
cmake -S llvm-project/llvm -B llvm-build -G Ninja \
  -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX=/path/to/llvm-21.1 \
  -DLLVM_ENABLE_PROJECTS='clang;clang-tools-extra' \
  -DLLVM_BUILD_LLVM_DYLIB=ON -DLLVM_LINK_LLVM_DYLIB=ON \
  -DCLANG_LINK_CLANG_DYLIB=ON -DCLANG_PLUGIN_SUPPORT=ON
cmake --build llvm-build
cmake --install llvm-build
```

Configure on each native target for Linux x86-64, Linux AArch64 and macOS ARM64.
Use the same C++ standard library and ABI as the host. A toolchain outside the supported
series requires independent compatibility validation before support can be enabled.

The CMake package is `ClangWSL`. The exported libraries have the `ClangWSL::` namespace and
require the same LLVM/Clang major and minor version used for an install; patch versions may differ.
Enable C and C++ in a consumer
because LLVM distributions may use C during dependency detection.

```cmake
cmake_minimum_required(VERSION 3.25)
project(Consumer LANGUAGES C CXX)
find_package(ClangWSL 1 REQUIRED CONFIG)
add_executable(consumer main.cpp)
target_link_libraries(consumer PRIVATE ClangWSL::wsl_core)
```

Point `CMAKE_PREFIX_PATH` at both install prefixes. The repository's `tests/package` directory
provides a runnable consumer. Load the installed module in the actual clang-tidy host with
`--list-checks` as part of package verification.

## Compiler commands

Use `-p build` for an explicit compilation database or omit it to search from the
translation-unit path. The formatter honors command working directories, architecture and
language flags, headers, defines and explicit resource directories. A compilation command starts
with a Clang or GCC-style driver name. Wrapper executables, response files, compiler plugins and
Clang CL driver mode are unsupported. Use `--compile-command=N` to select a zero-based command
when multiple commands exist. Compiler arguments after `--` are interpreted from the invocation
working directory.

For a header use explicit compiler arguments, or pass `--tu path/to/including.cpp` to parse a
known including TU from the database. Repeat `--tu` with the full set of applicable TUs when
reconciling header edits. The formatter compares their outputs and decisions and returns a
safety conflict before writing if they disagree. This can serve as the external reconciliation
step when `Safety.IncludeHeaders` is enabled in clang-tidy. Clang-tidy's own header filtering
also applies. Use stdin with `--assume-filename` to provide an unsaved overlay for the file.
The assumed path is used for language, configuration and compiler-context lookup.

## Editor and CI

A stdin editor command can use an existing database while preserving the original file until the
editor accepts the formatted buffer.

```sh
clang-wsl-format --assume-filename=/work/src/a.cpp -p /work/build
```

For clang-tidy, configure one aggregate check with fixes that bypass subsequent formatting.

```yaml
Checks: '-*,wsl-style'
FormatStyle: none
CheckOptions:
  wsl-style.ConfigFile: .clang-wsl
```

Omit `ConfigFile` for nearest-file discovery. The tidy option resolves a relative path from
each source file's parent directory. The formatter option `--wsl-config` resolves a relative
path from the invocation directory.

For CI, run the formatter on the actual compile commands and use enforcement exit status.

```sh
clang-wsl-format --dry-run --Werror -p build src/a.cpp src/b.cpp
```

`--diff` emits a unified diff. JSON replacements are grouped under a `files` array with each
entry providing `file` and `replacements`. XML has a `replacements` root and `replacement`
elements with `file`, `offset`, and `length` attributes. Offsets and lengths refer to original
input bytes. Ranges use inclusive one-based `--lines=N:M` or byte-based `--offset` and
`--length`. LibFormat edits outside the requested range produce a safety error unless expansion
is enabled. WSL skips gaps outside the range. `--explain` prints WSL reasons to stderr.
`--verify-parse` reparses the final buffer as a separate validation step.

Exit statuses are 0 for success, 1 for enforced changes, 2 for CLI or configuration errors,
3 for missing or unsupported compilation context, 4 for parse failures, 5 for safety conflicts,
6 for I/O failures and 7 for a detected runtime Clang ABI version mismatch.

## File writes

In-place mode requires a regular source file and rejects a final-component symlink. It preserves
mode bits, compares the original identity and bytes again before committing, then renames a temporary
sibling. This is a per-file optimistic concurrency check. POSIX rename does not offer a portable
compare-and-swap against a writer racing the final check. No cross-file transaction is provided.

## Verification

Run the CTest suite, which invokes lit and FileCheck against the actual plugin host.
The release build also runs `wsl.package`, which stages a temporary installation,
builds an external CMake consumer, and exercises the installed formatter and
clang-tidy module with the integration suite.
For the source and frontend fuzz smoke test, configure a second build with Clang,
`-DWSL_SANITIZE=ON -DWSL_FUZZ=ON`, and run the ASan/UBSan tests.

```sh
cmake --build build-sanitize --target wsl_fuzz wsl_core_test wsl_source_test wsl_ast_test wsl_io_test
ctest --test-dir build-sanitize -R 'wsl\.(core|source|ast|io|fuzz)$' --output-on-failure
```

See the [benchmark instructions](../benchmarks/README.md) for performance verification.
