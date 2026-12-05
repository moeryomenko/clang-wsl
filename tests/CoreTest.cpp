#include "wsl/Core.h"

#include <cstdlib>
#include <initializer_list>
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

Block makeBlock(std::initializer_list<Kind> kinds) {
    Block block;
    std::size_t offset = 1;
    for (auto kind : kinds) {
        Statement statement;
        statement.kind = kind;
        statement.bytes = {offset + 2, offset + 5};
        Boundary boundary;
        boundary.gap = {offset, statement.bytes.begin};
        block.statements.push_back(statement);
        block.boundaries.push_back(boundary);
        offset = statement.bytes.end;
    }
    Boundary end;
    end.gap = {offset, offset + 2};
    block.boundaries.push_back(end);
    block.tokenLineCount = static_cast<unsigned>(kinds.size());
    return block;
}

std::vector<Decision> decisions(const Block &block, const Config &config = {}) {
    return get(plan(get(analyze({{block}}, config)), config));
}

void configTests() {
    const auto c =
        get(parseConfig("Rules: {Case: true}\nWhitespace: {CaseMaxLines: 5}\n", "test.yaml"));
    check(c.enabled(Rule::Case) && c.enabled(Rule::If));
    check(c.caseMaxLines == 5 && c.branchMaxLines == 2);
    const auto dumped = dumpConfig(c);
    check(get(parseConfig(dumped, "roundtrip")).caseMaxLines == 5);
    check(get(parseConfig("", "empty")).enabled(Rule::If));
    const auto empty =
        get(parseConfig("Exclusions: []\nErrorHandling: {ResultTypes: []}\n", "empty"));
    check(get(parseConfig(dumpConfig(empty), "roundtrip")).resultTypes.empty());
    check(get(parseConfig(dumpConfig(empty), "roundtrip")).exclusions.empty());
    for (const auto *invalid :
         {"Unknown: true", "Version: 2", "Rules: {If: maybe}", "Version: '1'",
          "Rules: {If: \"true\"}", "Exclusions: [42]", "Version: 1\nVersion: 1",
          "Whitespace: {MaxEmptyLines: -1}", "Whitespace: {MaxEmptyLines: 0}",
          "Grouping: {CuddleMaxStatements: 10001}", "Exclusions: ['[']",
          "ErrorHandling: {CustomPatterns: [{}]}", "Version: 1\n---\nVersion: 1"}) {
        auto result = parseConfig(invalid, "invalid.yaml");
        check(!result);
        llvm::consumeError(result.takeError());
    }
}

void matrixTests() {
    for (const auto left :
         {Kind::Initialized, Kind::Assignment, Kind::Expression, Kind::Uninitialized, Kind::Type}) {
        for (const auto right : {Kind::Initialized, Kind::Assignment, Kind::Expression,
                                 Kind::Uninitialized, Kind::Type}) {
            auto block = makeBlock({left, right});
            const bool standalone = left == Kind::Uninitialized || left == Kind::Type ||
                                    right == Kind::Uninitialized || right == Kind::Type;
            const bool assignments = left == Kind::Assignment && right == Kind::Assignment;
            check(decisions(block)[1].action == (assignments ? Action::Cuddle : Action::Separate));
            block.statements[0].writes = {2, 1, 1};
            block.statements[1].reads = {1};
            check(decisions(block)[1].action == (standalone ? Action::Separate : Action::Cuddle));
        }
    }

    auto block = makeBlock({Kind::Assignment, Kind::Assignment, Kind::Return});
    Config c;
    c.assignmentMode = AssignmentMode::Related;
    auto d = decisions(block, c);
    check(d[1].action == Action::Separate && d[2].rule == Rule::Return);
    block.tokenLineCount = 2;
    check(decisions(block, c)[2].action == Action::Preserve);
    block.boundaries[1].protectedGap = true;
    check(decisions(block, c)[1].action == Action::Protected);

    block = makeBlock({Kind::Initialized, Kind::Assignment});
    block.statements[0].definitions = {1};
    block.statements[1].reads = {1};
    c.assignmentMode = AssignmentMode::Exclusive;
    check(decisions(block, c)[1].action == Action::Separate);
    block.statements[0].kind = Kind::Expression;
    c.rules[static_cast<std::size_t>(Rule::AfterExpression)] = true;
    check(decisions(block, c)[1].rule == Rule::AfterExpression);
}

void groupTests() {
    auto block = makeBlock({Kind::Assignment, Kind::Assignment, Kind::Assignment, Kind::Assignment,
                            Kind::If, Kind::Assignment, Kind::If});
    for (auto &statement : block.statements)
        statement.writes = {1};
    block.statements[4].header = block.statements[6].header = {1};
    Config c;
    for (unsigned limit = 0; limit <= 2; ++limit) {
        c.cuddleMaxStatements = limit;
        auto d = decisions(block, c);
        check(d[4 - limit].action == Action::Separate && d[4 - limit].rule == Rule::CuddleLimit);
        check(d[6].action == (limit == 0 ? Action::Separate : Action::Cuddle));
        auto spaced = block;
        for (auto &boundary : spaced.boundaries)
            boundary.emptyLines = 4;
        const auto perturbed = decisions(spaced, c);
        for (const auto i : {1U, 2U, 3U, 4U, 5U, 6U})
            check(d[i].action == perturbed[i].action);
    }

    c.rules[static_cast<std::size_t>(Rule::CuddleGroup)] = true;
    check(decisions(block, c)[4].rule == Rule::CuddleLimit);
    block.boundaries[4].errorCheck = true;
    auto d = decisions(block, c);
    check(d[2].rule == Rule::CuddleLimit && d[4].rule == Rule::ErrorCheck);
    c.cuddleMaxStatements = 0;
    check(decisions(block, c)[4].rule == Rule::CuddleLimit);
    c.rules[static_cast<std::size_t>(Rule::CuddleLimit)] = false;
    check(decisions(block, c)[4].rule == Rule::ErrorCheck);

    c = Config{};
    c.cuddleMaxStatements = 2;
    block.statements[1].writes = {2};
    check(decisions(block, c)[2].rule == Rule::CuddleLimit);
    c.rules[static_cast<std::size_t>(Rule::Assignment)] = false;
    d = decisions(block, c);
    check(d[2].action == Action::Preserve && d[4].rule == Rule::ErrorCheck);

    block = makeBlock({Kind::Assignment, Kind::If});
    block.statements[0].writes = {1};
    block.statements[1].firstBody = {1};
    block.statements[1].wholeBody = {2};
    check(decisions(block)[1].action == Action::Cuddle);
    c.allowWholeBlock = true;
    check(decisions(block, c)[1].action == Action::Separate);
}

} // namespace

int main() {
    configTests();
    matrixTests();
    groupTests();
}
