#include "wsl/Ast.h"
#include "wsl/Rewrite.h"
#include "clang/Tooling/Tooling.h"

#include <cstdlib>
#include <source_location>
#include <utility>

namespace {

using namespace wsl;

void check(bool condition, std::source_location location = std::source_location::current()) {
    if (!condition) {
        llvm::errs() << location.file_name() << ':' << location.line() << ": check failed\n";
        std::exit(1);
    }
}

template <class T> T get(llvm::Expected<T> value) {
    if (!value) {
        llvm::errs() << llvm::toString(value.takeError()) << '\n';
        std::exit(1);
    }
    return std::move(*value);
}

std::pair<std::string, std::vector<Decision>> formatSource(llvm::StringRef code,
                                                           const Config &config, bool c = false) {
    const std::string file = c ? "test.c" : "test.cpp";
    auto unit =
        clang::tooling::buildASTFromCodeWithArgs(code, {c ? "-std=c17" : "-std=c++23"}, file);
    check(unit && !unit->getDiagnostics().hasErrorOccurred());
    auto ast = get(collectAst(unit->getASTContext(), unit->getSourceManager().getMainFileID(), file,
                              config, {}));
    auto decisions = get(plan(get(analyze(ast.input, config)), config));
    auto edits = get(buildEdits(ast.source, decisions));
    auto output = get(clang::tooling::applyAllReplacements(code, edits));
    check(!validateTokens(ast.source, output, unit->getASTContext().getLangOpts()));
    return {output, decisions};
}

void checkDispatch() {
    constexpr llvm::StringLiteral input = R"(
struct Queue { int *try_pop(); } queue;
struct Worker { void enqueue(int); } workers[4];
struct Metrics { void increment(); } metrics;
int *select_cpu(int);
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
)";
    constexpr llvm::StringLiteral expected = R"(
struct Queue { int *try_pop(); } queue;
struct Worker { void enqueue(int); } workers[4];
struct Metrics { void increment(); } metrics;
int *select_cpu(int);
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
)";
    auto [output, decisions] = formatSource(input, {});
    if (output != expected)
        llvm::errs() << output;
    check(output == expected);
    check(formatSource(output, {}).first == output);
    unsigned errorChecks = 0;
    for (const auto &decision : decisions)
        errorChecks += decision.rule == Rule::ErrorCheck;
    check(errorChecks == 2);
}

void checkCases() {
    Config config;
    config.rules[static_cast<std::size_t>(Rule::Case)] = true;
    config.caseMaxLines = 1;
    constexpr llvm::StringLiteral input = R"(
int a(int x) {
    switch (x) {
    case 1:
    case 2:
        x += 2;
    case 3:
        switch (x) {
        case 4:
            ++x;
        }
        break;
    }
    return x;
}
)";
    const auto [output, decisions] = formatSource(input, config, true);
    check(llvm::StringRef(output).contains("case 1:\n    case 2:"));
    check(llvm::StringRef(output).contains("x += 2;\n\n    case 3:"));
    check(formatSource(output, config, true).first == output);
    for (unsigned limit : {0, 2}) {
        config.caseMaxLines = limit;
        const auto unchanged = formatSource(input, config, true).first;
        check(llvm::StringRef(unchanged).contains("x += 2;\n    case 3:"));
    }
}

void checkReferences() {
    constexpr llvm::StringLiteral input = R"(
struct Value {
    int data;
    void touch();
    Value &operator+=(int);
};
struct Pair { int left, right; };
void consume(int);
void run(Value &left, Value &right, Pair both) {
    left += 1;
    right += 2;
    left.touch();
    right.touch();
    right.touch();
    using Item = int;
    Item unused;
    auto [one, two] = both;
    consume(one);
    consume(two);
    {
        int one = 7;
        consume(one);
    }
}
template<class T> void runTemplate(T value) {
    int a = 1, b = 2;
    if constexpr (requires { value.touch(); }) {
        consume(b);
    }
    auto action = [] {

        consume(3);

    };
    action();
}
)";
    Config config;
    config.assignmentMode = AssignmentMode::Related;
    const auto [output, ignored] = formatSource(input, config);
    const llvm::StringRef result(output);
    check(result.contains("left += 1;\n\n    right += 2;"));
    check(result.contains("left.touch();\n\n    right.touch();\n    right.touch();"));
    check(result.contains("using Item = int;\n\n    Item unused;"));
    check(result.contains("auto [one, two] = both;\n    consume(one);\n\n    consume(two);"));
    check(result.contains("int a = 1, b = 2;\n    if constexpr"));
    check(result.contains("auto action = [] {\n        consume(3);\n    };"));
    check(formatSource(output, config).first == output);
}

void checkErrorAndResource() {
    constexpr llvm::StringLiteral input = R"(
namespace std {
template<class T> struct optional {
    bool has_value() const;
    explicit operator bool() const;
};
template<class T, class E> struct expected {
    bool has_value() const;
    explicit operator bool() const;
};
struct error_code { explicit operator bool() const; };
}
namespace project {
struct Guard { explicit Guard(int &); void validate(); };
int read_value();
}
int get();
void use(int);
void run(std::optional<int> arg, std::expected<int, int> value, std::error_code status, int &mutex) {
    auto a = arg;

    if (!a.has_value()) return;
    auto result = value;

    if (!result) return;
    auto b = status;

    if (b) return;
    bool c = true;

    if (!c) return;
    auto d = project::read_value();

    if (d < 0) return;
    project::Guard guard(mutex);

    guard.validate();
    project::Guard unrelated(mutex);
    use(get());
    throw 3;
}
)";
    auto config = get(parseConfig(R"(
ErrorHandling:
  CustomPatterns:
    - AcquisitionFunction: '::project::read_value'
      CompareOperator: lt
      CompareInteger: 0
RAII:
  CustomPatterns:
    - ResourceType: '::project::Guard'
      OperationMethod: validate
)",
                                  "test.yaml"));
    const auto [output, decisions] = formatSource(input, config);
    unsigned errors = 0, resources = 0;
    for (const auto &decision : decisions) {
        errors += decision.rule == Rule::ErrorCheck;
        resources += decision.rule == Rule::RAII;
    }
    check(errors == 4 && resources == 1);
    check(llvm::StringRef(output).contains("use(get());\n\n    throw 3;"));
}

void checkControls() {
    constexpr llvm::StringLiteral input = R"(
void use(int);
void run(int x, int (&values)[4]) {
    x = 1;

    while (x) { --x; }
    x = 2;

    do { --x; } while (x);
    x = 3;

    for (; x; --x) use(x);
    auto a = &values;

    for (auto v : *a) use(v);
    x = 1;

    switch (x) {
    default: break;
    }
    x = 3;

    if (int c = x; c) use(c);
    else if (x == 2) use(x);
    else use(0);
    try {

        throw x;

    } catch (int n) {

        use(n);

    }
    {}
}
)";
    const auto [output, ignored] = formatSource(input, {});
    const llvm::StringRef result(output);
    check(result.contains("x = 1;\n    while"));
    check(result.contains("x = 2;\n    do"));
    check(result.contains("x = 3;\n    for"));
    check(result.contains("auto a = &values;\n    for"));
    check(result.contains("x = 1;\n    switch"));
    check(result.contains("x = 3;\n    if"));
    check(
        result.contains("try {\n        throw x;\n    } catch (int n) {\n        use(n);\n    }"));
    check(formatSource(output, {}).first == output);
    const auto label = formatSource("int f(int x) {\n    ++x;\n    goto ready;\n"
                                    "ready:\n    return x;\n}\n",
                                    {}, true)
                           .first;
    check(llvm::StringRef(label).contains("goto ready;\n\nready:\n    return x;"));
}

} // namespace

int main() {
    checkDispatch();
    checkCases();
    checkReferences();
    checkErrorAndResource();
    checkControls();
}
