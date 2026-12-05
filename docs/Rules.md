# Whitespace rules

The nearest `.clang-wsl` overlays the built-in defaults by field. The checked-in
configuration lists the defaults. An explicitly selected configuration replaces discovery.
There is one YAML document per file and the schema version is 1. Limits accept integers
from 0 to 10,000. `MaxEmptyLines` must be at least one while a separation rule is enabled.
A configured list replaces its default, so an empty list clears it.

## Boundary precedence

| Priority | Rules | Behavior |
|---|---|---|
| 100 | Protection | Preserve barriers and protected gaps. |
| 90 | LeadingWhitespace, TrailingWhitespace | Remove interior empty lines next to braces. |
| 80 | ErrorCheck | Cuddle an adjacent acquisition and recognized check on the same storage. |
| 70 | Label, Case | Separate ordinary labels and optionally separate nonempty case segments. Preserve stacked labels. |
| 60 | Return, Branch, Exception, Coroutine | Separate eligible branches in long blocks. Throw uses the branch line threshold. Coroutine gates the handling of co_return and coroutine expressions. |
| 50 | CuddleLimit, CuddleGroup | Limit contiguous predecessors of an if, loop or switch. |
| 40 | If, Loop, Switch | Cuddle a predecessor whose storage intersects the control header or selected body references. Separate an unrelated predecessor. |
| 30 | AfterBlock, AfterExpression | Optionally separate after structural statements or expressions. |
| 20 | RAII | Cuddle a recognized resource acquisition with direct use. |
| 10 | Declaration, Assignment, Expression, Coroutine | Group related ordinary statements and compatible pairs of assignments. |
| 0 | ExcessWhitespace | Cap existing empty lines at `MaxEmptyLines`. |

For ordinary statements, the following rule matrix uses I for initialized declarations,
A for assignments and increments, E for expressions and D for other declarations.
The rule for the right statement owns the boundary, with D separation owned by Declaration.

| Previous / next | I | A | E | D |
|---|---|---|---|---|
| I | Related | Related | Related | Separate |
| A | Related | Compatible | Related | Separate |
| E | Related | Related | Related | Separate |
| D | Separate | Separate | Separate | Separate |

A shared storage identity, a producer-to-reader reference, or an identifiable receiver can
establish a formatting relationship. `Related` assignment mode requires common storage or a
dependency even for pairs of assignments. `Exclusive` mode and `AssignmentExclusive` separate
initialized declarations from assignments. A structural predecessor separates from a subsequent
ordinary statement. Unlisted pairs preserve their existing gap unless another rule applies.

Incidental blank lines do not establish group relationships. Every eligible predecessor in a
control group must individually refer to storage matched by the trigger. `AllowFirstInBlock`
includes the first explicit body statement. `AllowWholeBlock` takes precedence and includes
else branches. When the contiguous group exceeds `CuddleMaxStatements`, the default keeps the
last k eligible statements adjacent to the control statement. `CuddleGroup` separates the entire
group from the control statement on overflow, with the final ErrorCheck adjacency taking priority.
A zero limit separates every control predecessor and overrides ErrorCheck. Disabling CuddleLimit
disables the limit.

`BranchMaxLines` counts physical token-bearing lines inside the owning block, including nested
tokens. `CaseMaxLines=0` disables the case threshold, `1` separates each nonempty preceding case
segment and higher values compare its token-bearing lines against the threshold. Comments and
blank lines do not count. The case rule excludes its labels from the line count.

## Error and resource patterns

ErrorCheck recognizes direct contextual boolean tests and negation for configured result types
and raw pointers, `has_value()` for standard expected and optional, and equality or inequality
with a null pointer constant for recognized pointer types. A custom pattern uses at least one
acquisition selector and exactly one predicate form.

```yaml
ErrorHandling:
  CustomPatterns:
    - AcquisitionFunction: '::project::read_value'
      CompareOperator: lt
      CompareInteger: 0
    - ResultType: '::project::Result'
      PredicateMethod: failed
```

`AcquisitionFunction` and `ResultType` match exact canonical qualified names. When both appear,
both must match. `PredicateMethod` is an unqualified identifier. The comparison form requires a
signed integer literal and one of `eq`, `ne`, `lt`, `le`, `gt`, or `ge`. The operand must be
the immediately preceding declaration or assignment target.

```yaml
RAII:
  CustomPatterns:
    - ResourceType: '::project::Guard'
      OperationFunction: '::project::validate'
      ArgumentIndex: 0
    - ResourceType: '::project::Guard'
      OperationMethod: validate
```

Each entry specifies either an exact qualified operation function with a zero-based argument
index or an unqualified method with an implicit receiver. The argument or receiver must identify
the acquired guard or its single constructor argument. A resource type listed in `ResourceTypes`
can also cuddle a direct guard reference. Relationships through aliasing or arbitrary objects
accessed after taking a lock are outside this model.

## Source protection

Both adapters preserve comments, directives, inactive code, macro expansions, line splices,
and applicable NOLINT regions. Use standalone `// wsl-off` and `// wsl-on` comments to protect
a region. A repeated off marker leaves the region open, an unmatched on has no effect, and an
unmatched off protects to EOF. The same rules apply to `clang-format off` and `clang-format on`.
NOLINT annotations select `wsl-style` by name or glob. The formatter establishes protection
before LibFormat and carries it forward through the replacement map.

In strict mode, a detected use of `__LINE__`, `#line`, `__builtin_LINE`,
`std::source_location::current`, or a configured qualified name in
`Safety.LineSensitiveAPIs` protects the file. Detection through other TUs, headers,
default arguments, and indirect expansions is incomplete. Token and comment equality
cannot establish universal semantic equivalence.

The adapters preserve ambiguous AST ranges, conflicting source-spelled template summaries,
and unknown control dependencies when no lexical declaration relationship can be established.
Generated files are identified by configured path globs and explicit generated markers.
`ReportSkippedRegions` enables a formatter notice when protected intervals are present.
The formatter rejects LibFormat changes intersecting protection, with explicit
`--fallback-wsl-only` available for that conflict. Mixed line endings are protected.
