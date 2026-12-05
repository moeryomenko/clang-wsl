# Frontend overhead benchmark

Run on Linux with Python 3.12+, a C compiler and LLVM/Clang 21.1.8. Build the clang-tidy
module in Release mode and use the exact clang-tidy host that was used to configure it.

```sh
python3 benchmarks/run.py --llvm /path/to/llvm-21.1 \
  --plugin build/libclang-wsl-tidy.so --workspace /tmp/clang-wsl-perf --samples 15
```

The runner fetches immutable source revisions and verifies SHA-256 digests before extracting.
Use `--offline` to reuse verified cached inputs. It compares pinned Clang with
`-fsyntax-only` against pinned clang-tidy with `wsl-style`, using the same language,
defines, and include directories. It warms both commands, alternates their order,
and records wall time and process peak RSS via `wait4`. Reported deltas include
the difference between the two executable entry points and the cost of the plugin.

| Workload | Revision and translation unit |
|---|---|
| LLVM | `2078da43e25a4623cab2d0d60decddf709aaea28`, `llvm/lib/Support/JSON.cpp` |
| liburing | `08468cc3830185c75f9e7edefd88aa01e5c2f8ab`, `src/setup.c` |
| fmt | `40626af88bd7df9a5fb80be7b25ac85b122d6c21`, `src/format.cc` |
| stdexec | `cf46329fe04126aeea2a3f522762b4a2b8372970`, `examples/hello_world.cpp` |

The default AST pass visits source-spelled nodes and caches per-statement summaries.
Array index and canonical storage lookups are conservative. Physical token lines use
file-wide indexes with per-statement slices. Sorting and indexing add logarithmic
operations to otherwise local traversal. Whole-body mode can accumulate repeated
reference unions in adversarially nested controls and can use quadratic space.

## Linux x86-64 results

Release build against LLVM 21.1.8 on `Linux-7.3.7-arch1-1-x86_64-with-glibc2.44`, with 15 measured runs per mode.
The benchmarked plugin SHA-256 is `4ee45785e2dd4fd2fa6e565b7a1407d0ec1242f105d1a924fa04ea790f85e654`.

| Workload | Median ms baseline → plugin | p95 ms baseline → plugin | Median peak RSS MiB baseline → plugin |
|---|---:|---:|---:|
| LLVM | 937.88 → 984.18 (+4.94%) | 953.50 → 998.29 (+4.70%) | 165.10 → 158.30 (-4.12%) |
| liburing | 34.31 → 39.87 (+16.21%) | 36.40 → 45.63 (+25.36%) | 80.66 → 72.78 (-9.78%) |
| fmt | 643.09 → 666.80 (+3.69%) | 663.31 → 695.26 (+4.82%) | 135.46 → 126.90 (-6.32%) |
| stdexec | 1857.78 → 2023.38 (+8.91%) | 1880.64 → 2039.24 (+8.43%) | 248.55 → 248.86 (+0.12%) |

Engineering targets are at most 10% median time overhead, 20% p95 time overhead,
and 10% median RSS overhead. These timings include clang-tidy startup.

- liburing (+16.21%) exceeded the median time target.
- liburing (+25.36%) exceeded the p95 time target.
