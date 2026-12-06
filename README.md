# clang-wsl

clang-wsl formats vertical whitespace between C and C++ statements using Clang's AST.
The same policy runs in `clang-wsl-format` and the `wsl-style` clang-tidy check.

## Build and verify

Use CMake 3.25+, a C++20 compiler and a matching LLVM, Clang and clang-tools-extra installation
from the 21.1.x or 23.1.x series. The build requires shared `LLVM` and `clang-cpp`, clang-tidy development headers,
resource headers and a clang-tidy executable that exports the plugin API. Tests also require
Python 3, lit and FileCheck.

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build --output-on-failure
cmake --install build --prefix /path/to/clang-wsl
```

For a toolchain installed under a custom prefix, pass `-DCMAKE_PREFIX_PATH=/path/to/llvm`.
If its library directory is outside the platform's shared-library search path, make it
available to both adapters when configuring and running.
Build the compiler distribution and this project with compatible C++ runtimes and ABI settings.
See the [integration guide](docs/Integration.md) for a pinned LLVM build recipe and installation
checks.

## Format a file

```sh
clang-wsl-format -p build src/a.cpp
clang-wsl-format --mode=wsl-only -i -p build src/a.cpp
clang-wsl-format --dry-run --Werror -p build src/a.cpp
clang-wsl-format --assume-filename=src/a.cpp -- -std=c++23 < src/a.cpp
```

`full` runs LibFormat and then WSL. `wsl-only` changes the whitespace between statements and
at block edges. `clang-format-only` runs the strict LibFormat stage. Provide a compilation
database or explicit Clang arguments after `--` in all three modes.

## Run clang-tidy

```sh
clang-tidy --load=/path/to/libclang-wsl-tidy.so --checks='-*,wsl-style' -p build src/a.cpp
clang-tidy --load=/path/to/libclang-wsl-tidy.so --checks='-*,wsl-style' \
  --fix --format-style=none -p build src/a.cpp
```

This module loads into clang-tidy. Use `clang-wsl-format` for the LibFormat pipeline.
See the [rule reference](docs/Rules.md) for defaults, grouping, and protected source regions.
