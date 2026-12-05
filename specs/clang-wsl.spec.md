# clang-wsl — implementation specification

Status: normative project requirements, version 1.0 draft. This document specifies software to implement, not an existing or tested implementation. MUST, MUST NOT, SHOULD and MAY express requirement strength.

## 1. Purpose and deliverables

Implement semantic vertical whitespace formatting for C and C++, inspired by bombsimon/wsl v5. Provide a shared policy engine, a dynamically loadable clang-tidy module, and a standalone LibFormat-based formatter. Provide an optional native clang-format loader patch as a separate deliverable if embedding in the actual upstream executable is required. Stock clang-format does not expose a documented general-purpose formatter plugin interface; do not claim that a shared library can be loaded by stock clang-format.

Required outputs: `libclang-wsl-tidy.so` (platform equivalent on macOS), `clang-wsl-format`, CMake package, default configuration, rule reference, test suite and integration documentation. Use C++20 and CMake 3.25+. Pin LLVM/Clang 21.1.x for the initial build, including matching clang-tools-extra; support other versions only after CI validation. No runtime dependencies beyond LLVM/Clang and the standard library. Support Linux x86-64/AArch64 and macOS ARM64. Source language support: C11/C17/C23 and C++17/20/23, plus later constructs recognized by the pinned frontend on a conservative basis.

## 2. Architecture

```text
clang-tidy --load                 clang-wsl-format
       |                                  |
diagnostic adapter                 LibFormat + frontend/VFS
       |                                  |
       +------ shared analysis API -------+
                       |
        source inventory + AST summaries
                       |
          boundary policy + group planner
                       |
          validated whitespace edits
```

Targets: `wsl_core` (IR/config/policy), `wsl_ast` (Clang traversal), `wsl_source` (lexer/protection), `wsl_rewrite` (edits), `wsl_format` (pipeline), `wsl_clang_tidy` (MODULE), `clang-wsl-format` (CLI). Core MUST NOT depend on clang-tidy or LibFormat. AST and source adapters own all Clang objects. Policy receives immutable value summaries. No mutable global analysis state. Use PIC for libraries linked into plugins. Match host compiler ABI, LLVM RTTI/exceptions settings and linkage; avoid duplicate LLVM registries. Fail configuration if required host symbols/libraries are unavailable. Test actual loading against the installed host, not only successful linking.

## 3. Source and semantic model

Analyze explicit direct children of each source-spelled compound statement. Treat an entire if/else chain, try/catch chain, loop, switch or nested compound as one parent-level statement. Analyze their bodies separately. Do not treat initializer lists or requires-expressions as statement blocks. Switch bodies require a dedicated lexical case partition: unwrap CaseStmt/DefaultStmt/LabelStmt chains, preserve consecutive labels, and assign each direct statement to one case segment. Do not double-count nested switch cases. Unbraced control bodies have no synthetic braces or artificial block-edge rules.

Each statement summary MUST contain file ID, half-open byte extent including terminator when present, kind, direct reads/writes/definitions, storage paths, receiver paths, control-header references, first-body references, whole-body references (optional), flags for implicit/dependent/macro/unknown, and token-bearing physical line intervals. Use canonical declaration identity within a TU; structured bindings map to their individual BindingDecl identities. Do not use identifier spelling as identity. Model a storage path as root declaration (or this-object identity), member chain and optional known constant index. Unknown pointer targets, aliasing references and dynamic indices are not proof of alias equality. Exact syntactic receiver identity is formatting evidence only. Function names, type names, enum constants and namespace names do not establish data relationships. Do not traverse lambda bodies or unevaluated operands as immediate runtime references; analyze lambda bodies independently. For dependent expressions, use known lexical declaration identities and preserve when evidence is insufficient.

Use ASTContext, RecursiveASTVisitor or explicit AST traversal, SourceManager, Lexer and PPCallbacks. Collect source-spelled constructs once. Handle implicit wrappers, overloaded operators, CXXForRangeStmt lowering and CoroutineBodyStmt original body. Deduplicate template instantiations by source identity; prefer pattern summaries. If equally valid summaries disagree, preserve the affected boundary. Compute summaries bottom-up, use compact symbol IDs and sorted/small sets. Do not retain AST pointers beyond frontend lifetime.

### 3.1 Classification

Kinds: initialized local variable, uninitialized local variable, local type/alias declaration, assignment, increment/decrement, expression, if, loop (for/range-for/while/do), switch, compound, try, return/co_return, branch (break/continue/goto), throw, label, fallthrough, empty, unknown. Recognize built-in and overloaded assignment operators; exclude comparisons. A declaration with mixed declarators remains atomic; aggregate references over all declarators. Unknown constructs are barriers, not guessed relationships.

### 3.2 Relations

For statement s, R(s), W(s), D(s) are read, write and declared storage identities. P(s)=W(s) union D(s); A(s)=R(s) union W(s) union D(s). Strong relation: P(a) intersects R(b). Shared-object relation: A(a) intersects A(b), or the same identifiable receiver path. For declarations only, a shared non-global input receiver also counts (e.g. image.width and image.height). Do not use shared function names or unknown effects. For control statement b, C(b) is header references plus first explicit body statement references if AllowFirstInBlock; if AllowWholeBlock, include body references instead. For if chains use the initial condition and then-body for default matching; whole-body mode includes else branches. For do-while use the trailing condition and body. First-body collection excludes nested descendants of a control statement other than its header. A predecessor qualifies if A(a) intersects C(b). These are formatting relations, not runtime dependency proofs.

## 4. Normative boundary policy

A boundary is the gap between adjacent explicit statements or between a block brace and its nearest statement. Decisions: PRESERVE, CUDDLE (zero empty lines), SEPARATE (one empty line), NORMALIZE (cap existing empty lines), PROTECTED. For distinct same-line statements, CUDDLE means one newline, SEPARATE means two; only full formatter mode may split same-line statements, using LibFormat indentation or skipping if indentation cannot be established. WSL-only and clang-tidy preserve same-line gaps by default. Empty blocks are unchanged. Existing indentation of the right-hand token is preserved in WSL-only mode.

A rule produces a constraint, not an edit. Evaluate in this order; higher priority wins. Ties favor SEPARATE. PROTECTED is absolute. Disabled checks contribute nothing.

| Priority | Rule | Required behavior |
|---:|---|---|
| 100 | protection | preserve protected gaps and source regions |
| 90 | block edges | remove empty lines after opening/before closing brace |
| 80 | error-check | cuddle adjacent acquisition/assignment and recognized check, except when CuddleMaxStatements=0 |
| 70 | label/case | separate ordinary labels from preceding statements; never split stacked case labels; optional case-length policy |
| 60 | return/branch/throw | separate when owning block exceeds BranchMaxLines; otherwise permit cuddling, without forcing removal of intentional blank lines |
| 50 | group limit | enforce maximum contiguous qualifying predecessors of control statements |
| 40 | control | cuddle qualifying direct predecessor; separate nonqualifying predecessor |
| 30 | optional after-block/after-expression | separate after selected kinds, except higher-priority rules |
| 20 | RAII | cuddle recognized acquisition and direct use/validation |
| 10 | declaration/assignment/expression | apply pairwise grouping matrix |
| 0 | normalize | cap blank lines, otherwise preserve |

Rule priorities apply only at the relevant boundary. Block edges are separate from inter-statement gaps. The error rule cannot authorize an edit through a barrier. With zero cuddle limit, control predecessors are separated including error checks; emit configuration warning explaining this override.

### 4.1 General pairwise matrix

The row is previous statement and column is next statement. I = initialized declaration, A = assignment/increment, E = ordinary expression, D = uninitialized/type declaration. `related` means cuddle on relation, otherwise separate. `compatible` means cuddle by default; Related assignment mode requires common storage or strong dependency. Exclusive assignment mode separates I from A. D always separates from adjacent ordinary statements. Unknown kinds preserve. Structural predecessor (if/loop/switch/try/compound) followed by ordinary statement separates by default. For other unlisted pairs preserve, unless a higher rule applies.

| previous / next | I | A | E | D |
|---|---|---|---|---|
| I | related | related | related | separate |
| A | related | compatible | related | separate |
| E | related | related | related | separate |
| D | separate | separate | separate | separate |

The `declaration`, `assignment`, `expression` rule owner is selected by next statement kind, with D separation owned by declaration. A pair is evaluated once. `after-expression` overrides general grouping when enabled. Assignment compatible mode deliberately allows independent assignments. C++ declarations differ from Go var declarations; this matrix is a deliberate adaptation, not exact Go parity.

### 4.2 Group planner

Compute candidate boundaries without using existing blank lines as evidence of semantic relation. For each control trigger with CuddleMaxStatements=k, inspect maximal contiguous suffix of eligible predecessor statements linked by candidate CUDDLE decisions, stopping at a barrier, noneligible predecessor, or separate decision. Every predecessor in suffix MUST individually intersect C(trigger). If suffix exceeds k, default mode separates boundary immediately before the last k predecessors; CuddleGroup mode separates immediately before trigger instead. k=0 separates immediately before trigger. If an earlier cuddled predecessor does not qualify, split before qualifying suffix. Apply group constraints in source order; never remove a separation introduced by the group planner. Error-check may retain the final adjacent boundary for k>=1, but must not defeat the limit by retaining earlier predecessors. Group planning MUST be independent of original whitespace and idempotent. Explicitly test k=0,1,2, long groups, multiple triggers and disabled general rules.

### 4.3 Branch/case length

BranchMaxLines default 2. Count unique physical lines containing non-comment source tokens within the owning explicit block interior (exclude its enclosing braces, include nested source tokens and the branch itself). Ignore blank lines. If count exceeds threshold, separate a non-first branch from its predecessor. CaseMaxLines default 0 (disabled); 1 means always separate nonempty case segments; larger values separate when preceding segment exceeds limit by the same token-line metric, excluding labels. Do not split stacked labels. Never add whitespace after a final branch solely for the case rule if the next token closes the switch. LibFormat may change token-bearing line count; compute WSL after LibFormat.

### 4.4 Error and resource recognition

Recognize canonical specializations of std::expected, optional, error_code, unique_ptr, shared_ptr and raw pointers. Match direct contextual boolean tests, logical negation, recognized has_value calls, and null comparisons on the exact acquired symbol. For error_code support direct bool and configured equality comparisons. Configurable project patterns: exact qualified canonical type/function names, predicate method, comparison operator and literal, acquisition return/assignment target. Do not infer errors from variable names or all bools. Require immediate adjacency and direct identity. Do not move checks. RAII: recognize configured canonical guard/resource types; direct guard or resource references and explicitly configured mutex/resource associations can qualify. Never assume a lock protects an arbitrary adjacent object. Recognize co_await/co_yield as source-level expressions and co_return as return. Ignore implicit coroutine operations. Throw follows branch rules; catch adjacency is structural and never rewritten as an inter-statement gap.

## 5. Source safety and edit contract

Use half-open byte ranges in immutable buffers. Determine complete statement extent by lexing, including semicolons after AST end locations; distinguish compound/control extents and null statements. Validate same FileID and monotonic non-overlapping extents. Do not use expansion-to-spelling conversion to authorize macro edits. Protect macro definitions, expansion statements and gaps touching ambiguous macro locations; directives, escaped-newline splices, skipped conditional regions, comments, generated/system files, invalid AST ranges, and clang-format off/on regions. Protect NOLINT/NOLINTNEXTLINE/NOLINTBEGIN/END for applicable checks in both adapters; resolve against original source before edits. Provide wsl-off/on comments with documented pairing; unmatched off protects to EOF. Default comments policy: any gap containing a comment is preserved; trailing comments may be handled only by an explicitly tested lexer ownership strategy. Never edit comment bytes. Ignore whitespace inside literals and raw strings. Preserve BOM, final-newline state in WSL-only mode, LF/CRLF convention; mixed endings reject or preserve per-gap, never silently normalize.

A whitespace-only edit can change preprocessing and observable line numbers. Protect line-sensitive files in strict mode on detected __LINE__, #line, __builtin_LINE, std::source_location::current (including visible default-argument use) and configured APIs; document incomplete detection across TUs, headers and indirect expansion. Never claim universal semantic equivalence. Disable token-changing LibFormat options and validate full pipeline token/comment equality in strict mode. If protection intersects a LibFormat edit, reject the full operation or explicitly fall back to WSL-only; do not partially apply a conflicting edit set. Invalid syntax or frontend errors: no edits by default. Never write intermediate content.

Each edit = file identity, original byte offset, length, replacement text, rule ID. Only whitespace gap changes are allowed by WSL. Validate original bytes, protection intervals, range membership and edit conflicts; identical edits deduplicate, nonidentical overlaps fail. Apply in descending offset order or via tooling::Replacements. Re-lex output in strict validation mode and compare token spelling, comment bytes and protected slices. A separate test mode reparses output. Atomic per-file writes via temporary sibling + rename, preserve permissions; reject symlinks by default and detect concurrent changes before commit. No cross-file atomicity promise.

## 6. Public interfaces

Core interfaces (illustrative C++ signatures, exact names normative):

```cpp
struct AnalysisInput; struct AnalysisResult; struct Config;
struct Boundary; struct Decision; struct Edit;
llvm::Expected<AnalysisResult> analyze(const AnalysisInput&, const Config&);
llvm::Expected<std::vector<Decision>> plan(const AnalysisResult&, const Config&);
llvm::Expected<clang::tooling::Replacements> buildEdits(/* source, decisions */);
```

Use explicit file/offset/rule IDs and owned strings where required. No cross-TU pointer identity. Error values contain structured code, file, offset and reason. Diagnostic order stable by canonical file path, byte offset, rule ID.

### 6.1 clang-tidy

Register `wsl-style` using ClangTidyModuleRegistry and ClangTidyCheckFactories. Use registerMatchers with source-spelled compound statements and registerPPCallbacks to collect protection. Finalize after TU collection (onEndOfTranslationUnit or equivalent supported API). Emit one diagnostic per boundary via diag and FixItHint::CreateReplacement; message includes rule ID, actual/expected gap, reason. Unified check is the only required clang-tidy check; rule selection is in shared YAML, avoiding duplicate fixes from multiple check instances. Optional individual checks must use a shared coordinator or reject concurrent activation with aggregate. Respect clang-tidy suppression and diagnostic filtering; formatter mirrors documented suppression semantics. Skip headers by default. With headers enabled, external runner reconciles per-TU replacement sets; disagreeing decisions preserve/report conflict. Do not promise clang-tidy itself globally coordinates TUs.

```sh
clang-tidy --load=/path/libclang-wsl-tidy.so --checks='-*,wsl-style' -p build src/a.cpp
clang-tidy --load=/path/libclang-wsl-tidy.so --checks='-*,wsl-style' --fix --format-style=none -p build src/a.cpp
```

`.clang-tidy`:
```yaml
Checks: '-*,wsl-style'
FormatStyle: none
CheckOptions:
  wsl-style.ConfigFile: .clang-wsl
```

### 6.2 LibFormat formatter

Pipeline: load source/config/compilation context; establish protection from original source; run clang::format::getStyle and reformat on allowed ranges; validate edits against original protection and strict token policy; apply to memory; map ranges and suppression intervals to new buffer; parse via Clang Tooling using overlay InMemoryFileSystem over real filesystem; collect AST and preprocessing summaries; evaluate WSL; validate and apply final edits; emit output or atomically commit. WSL is final. No uncontrolled subsequent formatting. Original protection may require a preprocessing pass; do not promise exactly one frontend invocation if strict protection requires additional analysis. Replacements mode MUST express offsets relative to original input; compose edit sets or compute a validated diff, never return intermediate offsets.

Use compile_commands.json with working directory, target, include paths, defines, resource directory, language and standard. Remove output/dependency-generation flags via supported argument adjusters. Reject unsupported compiler commands or missing context unless explicit `--` compiler arguments provided. Multiple commands: require explicit selection or identical decisions across configurations. Header: require explicit TU context or command; otherwise skip/reject. stdin requires assume-filename and overlays that file. Reject parse errors without writing. Optional fallback conventional formatting must be explicit, report skipped semantic pass and never silently succeed as WSL enforcement.

CLI: `clang-wsl-format [-i] [-p build] [--style=file] [--wsl-config=path] [--mode=full|wsl-only|clang-format-only] [--dry-run] [--Werror] [--diff] [--explain] [--assume-filename=path] [--lines=N:M | --offset=N --length=N] [--output-replacements-xml | --output-replacements-json] [--dump-config] [--version] files... [-- compiler-args]`. Range mode forbids outside edits unless explicit expansion enabled; reject if LibFormat expands beyond allowed range. Analysis may inspect entire TU. Output modes mutually exclusive where ambiguous; multiple files require in-place/check/diff/replacement output. Standard output reserved for requested result; diagnostics stderr. Exit 0 success, 1 violations with enforcement, 2 configuration/CLI, 3 missing context, 4 parse, 5 safety/conflict, 6 I/O, 7 ABI mismatch. Version output includes exact LLVM build compatibility metadata.

### 6.3 Optional native clang-format extension

If native plugin deliverable is selected, maintain a separate patch against pinned LLVM. Add explicit --load, --plugin-config, --compile-commands; implement post-LibFormat stage, not AST logic inside token annotator. Define a versioned C ABI with struct_size/version, UTF-8 bytes plus length, filename, working directory, compile argv, allowed ranges, host allocator/free or callback-based edit sink. No C++ objects/exceptions cross ABI. Validate ABI before invoking; load only explicit trusted CLI paths; no auto-loading from repo configuration. Order plugins by CLI order, validate replacements per stage, compose original-offset edits, fail transaction on conflict. Add loader tests for incompatible ABI, missing symbols, duplicate loads, invalid ranges, stage order and plugin errors. This is a proposed patch, not an existing stock clang-format interface. The primary standalone deliverable MUST work without it.

## 7. Configuration

Use LLVM YAML parser with strict schema validation. Nearest `.clang-wsl` replaces defaults field-by-field; no implicit recursive inheritance in v1. Explicit config path relative to invocation cwd for CLI, relative to source-directory discovery for tidy relative option (document this convention). Unknown keys, wrong types, negative or excessive limits and invalid patterns fail before edits. CLI overrides last. The same resolved config must drive both adapters.

```yaml
Version: 1
Rules:
  LeadingWhitespace: true
  TrailingWhitespace: true
  ExcessWhitespace: true
  Assignment: true
  Declaration: true
  Expression: true
  If: true
  Loop: true
  Switch: true
  Return: true
  Branch: true
  Label: true
  ErrorCheck: true
  RAII: true
  Coroutine: true
  Exception: true
  CuddleLimit: true
  Case: false
  AfterBlock: false
  AfterExpression: false
  AssignmentExclusive: false
  CuddleGroup: false
Whitespace:
  MaxEmptyLines: 1
  BranchMaxLines: 2
  CaseMaxLines: 0
Grouping:
  CuddleMaxStatements: 1
  AllowFirstInBlock: true
  AllowWholeBlock: false
  AssignmentMode: Compatible
ErrorHandling:
  ResultTypes: ['::std::expected', '::std::optional', '::std::error_code', '::std::unique_ptr', '::std::shared_ptr']
  CustomPatterns: []
RAII:
  ResourceTypes: ['::std::lock_guard', '::std::unique_lock', '::std::shared_lock', '::std::scoped_lock']
  CustomPatterns: []
Safety:
  ProtectLineSensitiveCode: true
  IncludeHeaders: false
  IncludeGenerated: false
  ReportSkippedRegions: false
Formatting:
  ExpandRanges: false
  PreserveLineEndings: true
Exclusions: ['third_party/**', 'vendor/**', 'generated/**']
```

MaxEmptyLines MUST be >=1 when any separation rule enabled. Disabled CuddleLimit makes k irrelevant. AllowWholeBlock takes precedence over AllowFirstInBlock. CuddleGroup changes overflow behavior only. Macro/directive/comment protection is mandatory, not a bypass flag. CustomPatterns entries must have documented exact matching schema: AcquisitionFunction (optional qualified name), ResultType (optional qualified name), PredicateMethod (optional identifier), CompareOperator (optional eq/ne/lt/le/gt/ge), CompareInteger (optional signed integer), with at least one acquisition selector and one predicate selector; RAII patterns use ResourceType and OperationFunction or OperationMethod with explicit argument/receiver identity relation. Reject ambiguous combinations. Generated-file detection uses configured globs and explicit generated markers; no arbitrary filename guesses.

Baseline `.clang-format` (validate with pinned binary):
```yaml
BasedOnStyle: LLVM
IndentWidth: 4
ColumnLimit: 100
MaxEmptyLinesToKeep: 1
KeepEmptyLines:
  AtStartOfBlock: false
  AtStartOfFile: false
  AtEndOfFile: false
SeparateDefinitionBlocks: Always
AllowShortBlocksOnASingleLine: Never
AllowShortFunctionsOnASingleLine: None
AllowShortIfStatementsOnASingleLine: Never
AllowShortLoopsOnASingleLine: false
AllowShortLambdasOnASingleLine: None
BreakBeforeBraces: Attach
SortIncludes: Never
InsertBraces: false
RemoveBracesLLVM: false
FixNamespaceComments: false
ReflowComments: false
```
The baseline is illustrative until parsed by the pinned binary. Do not add WSL keys to stock FormatStyle. Strict mode must validate actual edits rather than rely solely on these options.

## 8. Required output example

Input:
```cpp
void dispatch() {

    auto task = queue.try_pop();

    if (!task) {
        return;
    }
    auto cpu = select_cpu(*task);
    if (!cpu) {
        return;
    }
    workers[*cpu].enqueue(*task);
    metrics.increment();
    return;

}
```
Expected (task/cpu recognized or dependency-based control matching):
```cpp
void dispatch() {
    auto task = queue.try_pop();
    if (!task) {
        return;
    }

    auto cpu = select_cpu(*task);
    if (!cpu) {
        return;
    }

    workers[*cpu].enqueue(*task);

    metrics.increment();

    return;
}
```

## 9. Verification and acceptance

Use CTest, LLVM lit/FileCheck and unit tests. Test policy separately from AST and source adapters. Golden fixtures contain input, expected output, diagnostics and config. Test both C and C++; compile with explicit flags and synthetic headers where appropriate. Required matrix:

| Area | Required cases |
|---|---|
| Edges | empty block, leading/trailing whitespace, multiple blanks, standalone compound |
| Assignments | built-in/overloaded, compound, inc/dec, compatible/related/exclusive |
| Declarations | initialized/uninitialized, aliases, structured bindings, multi-declarator, shadowing |
| Expressions | common receiver, unrelated calls, same field different receiver, alias uncertainty |
| Control | if/else chains, init statements, constexpr, all loops, switch, first/whole body toggle |
| Group limit | zero/one/two, overflow, unrelated prefix, CuddleGroup, error override, multiple triggers |
| Branches | short/long, first branch, nested blocks, throw, co_return, physical multiline expressions |
| Cases | stacked labels, fallthrough, nested switch, threshold 0/1/N |
| Error/RAII | expected/optional/error_code/pointers, custom predicates, false positive bools, unknown lock association |
| AST | templates/patterns, dependent nodes, lambdas, implicit coroutine operations, requires and aggregate initializers |
| Protection | macro body/expansion, inactive code, directives, line splices, comments, raw strings, NOLINT, off/on, line-sensitive APIs |
| Source | LF/CRLF/mixed endings, BOM, Unicode byte offsets, missing final newline, same-line statements |
| Integration | plugin load, config errors, missing DB, stdin, VFS, headers, multiple commands, invalid input, original-offset replacements, range bounds |
| I/O | concurrent file change, permission failure, symlink, atomic write, no edits on failure |

Properties: F(F(x))=F(x) byte-for-byte for WSL-only and full pipeline; original token spellings and comments equal after WSL; protected ranges unchanged; output parses for valid input; edits nonoverlapping; deterministic results across repeated/parallel runs; tidy and WSL-only equivalent for same context, config and suppression; full replacement output applies to original and equals final output. Fuzz whitespace perturbations and malformed source with ASan/UBSan. Explicitly test policy conflicts and pipeline oscillations; any oscillation is release-blocking. If LibFormat removes required WSL blanks or changes grouping on subsequent run, adjust profile/pipeline and test, not repeated unbounded formatting.

Benchmark frontend-only versus plugin using pinned revisions of LLVM, liburing, fmt and stdexec with reproducible commands. Target median added analysis time <=10%, p95 <=20%, median RSS <=10%; these are engineering goals, not measured claims. Avoid repeated whole-subtree traversal; target near-linear work in AST nodes, statements and references for default mode. Whole-body reference unions can be superlinear in adversarial nesting; use lazy summaries or indexed queries and report complexity. Parallelize per file/TU; no shared mutable rule state.

Release gates: successful native plugin load; both adapters build and run; all mandatory rules and configuration validated; safety, idempotence, adapter equivalence and golden tests pass; sanitizer/fuzz smoke tests pass; performance report published; package includes version, license, default config and editor/CI examples. Optional native clang-format patch has separate release gate and is not required for primary release. Document all unsupported constructs and skipped-region diagnostics. No claim of implementation completion until gates run successfully.

## 10. References and decisions

- https://github.com/bombsimon/wsl — upstream whitespace-linter model; C/C++ rule mapping is intentionally adapted.
- https://pkg.go.dev/github.com/bombsimon/wsl/v5 — upstream group limit and configuration semantics.
- https://clang.llvm.org/extra/clang-tidy/ — plugin loading and fix workflow.
- https://clang.llvm.org/docs/LibFormat.html — embedding formatting functionality.
- https://clang.llvm.org/docs/ClangFormatStyleOptions.html — conventional formatter settings.
- https://clang.llvm.org/docs/LibTooling.html — compilation-context-aware frontend integration.

Design choices made for this specification: LLVM 21.1.x baseline, aggregate check as the required interface, strict conservative source policy, related initialized declarations, separate optional native loader patch. These are project requirements, not upstream guarantees. No implementation was compiled or benchmarked as part of this document.
