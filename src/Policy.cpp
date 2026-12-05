#include "wsl/Core.h"

#include <algorithm>
#include <tuple>

namespace wsl {
namespace {

bool intersects(const StorageSet &left, const StorageSet &right) {
    auto a = left.begin();
    auto b = right.begin();
    while (a != left.end() && b != right.end()) {
        if (*a == *b)
            return true;
        if (*a < *b)
            ++a;
        else
            ++b;
    }
    return false;
}

bool touches(const Statement &statement, const StorageSet &identities) {
    return intersects(statement.reads, identities) || intersects(statement.writes, identities) ||
           intersects(statement.definitions, identities);
}

bool related(const Statement &left, const Statement &right) {
    if (touches(left, right.reads) || touches(left, right.writes) ||
        touches(left, right.definitions))
        return true;
    if (left.kind == Kind::Initialized && right.kind == Kind::Initialized)
        return intersects(left.localInputReceivers, right.localInputReceivers);
    return intersects(left.receivers, right.receivers);
}

bool barrier(const Statement &statement) {
    return statement.implicit || statement.macro || statement.unknown ||
           statement.kind == Kind::Unknown;
}

bool structural(Kind kind) {
    return kind == Kind::If || kind == Kind::Loop || kind == Kind::Switch ||
           kind == Kind::Compound || kind == Kind::Try;
}

std::optional<Rule> ordinaryRule(Kind kind) {
    switch (kind) {
    case Kind::Initialized:
    case Kind::Uninitialized:
    case Kind::Type:
        return Rule::Declaration;
    case Kind::Assignment:
    case Kind::Increment:
        return Rule::Assignment;
    case Kind::Expression:
        return Rule::Expression;
    case Kind::Coroutine:
        return Rule::Coroutine;
    default:
        return {};
    }
}

std::optional<Rule> controlRule(Kind kind) {
    switch (kind) {
    case Kind::If:
        return Rule::If;
    case Kind::Loop:
        return Rule::Loop;
    case Kind::Switch:
        return Rule::Switch;
    default:
        return {};
    }
}

bool qualifies(const Statement &left, const Statement &right, const Config &config) {
    if (touches(left, right.header))
        return true;
    if (config.allowWholeBlock)
        return touches(left, right.wholeBody);
    return config.allowFirstInBlock && touches(left, right.firstBody);
}

Decision decision(const Boundary &boundary, Action action, Rule rule, const char *reason) {
    return {boundary, action, rule, action == Action::Separate ? 1U : 0U, reason};
}

Decision pairDecision(const Block &block, std::size_t index, const Config &config) {
    const auto &gap = block.boundaries[index];
    const auto &left = block.statements[index - 1];
    const auto &right = block.statements[index];
    const bool limit = config.enabled(Rule::CuddleLimit);
    const auto control = controlRule(right.kind);

    if (gap.protectedGap || barrier(left) || barrier(right) || gap.stackedCaseLabels)
        return decision(gap, Action::Protected, Rule::ExcessWhitespace, "protected statement gap");
    if (gap.errorCheck && config.enabled(Rule::ErrorCheck) &&
        (!limit || config.cuddleMaxStatements != 0))
        return decision(gap, Action::Cuddle, Rule::ErrorCheck, "adjacent result check");
    if (right.kind == Kind::Label && !gap.precedingCaseLines && config.enabled(Rule::Label))
        return decision(gap, Action::Separate, Rule::Label, "ordinary label");
    if (gap.precedingCaseLines && config.enabled(Rule::Case) && config.caseMaxLines != 0 &&
        (config.caseMaxLines == 1 || *gap.precedingCaseLines > config.caseMaxLines) &&
        *gap.precedingCaseLines != 0)
        return decision(gap, Action::Separate, Rule::Case, "preceding case length");

    std::optional<Rule> branch;
    switch (right.kind) {
    case Kind::Return:
        branch = Rule::Return;
        break;
    case Kind::CoReturn:
        if (config.enabled(Rule::Coroutine))
            branch = Rule::Return;
        break;
    case Kind::Branch:
        branch = Rule::Branch;
        break;
    case Kind::Throw:
        branch = Rule::Exception;
        break;
    default:
        break;
    }
    if (branch && config.enabled(*branch) && block.tokenLineCount > config.branchMaxLines)
        return decision(gap, Action::Separate, *branch, "owning block exceeds branch line limit");

    if (control && limit && config.cuddleMaxStatements == 0)
        return decision(gap, Action::Separate, Rule::CuddleLimit, "zero control predecessor limit");
    if (control && config.enabled(*control)) {
        if (qualifies(left, right, config))
            return decision(gap, Action::Cuddle, *control, "control predecessor references");
        if (left.dependent || right.dependent)
            return decision(gap, Action::Preserve, *control, "dependent control relationship");
        return decision(gap, Action::Separate, *control, "control predecessor references");
    }
    if (structural(left.kind) && config.enabled(Rule::AfterBlock))
        return decision(gap, Action::Separate, Rule::AfterBlock, "after structural statement");
    if (left.kind == Kind::Expression && config.enabled(Rule::AfterExpression))
        return decision(gap, Action::Separate, Rule::AfterExpression, "after expression");
    if (gap.resourceUse && config.enabled(Rule::RAII))
        return decision(gap, Action::Cuddle, Rule::RAII, "direct use of acquired resource");

    const auto owner = ordinaryRule(right.kind);
    const auto prior = ordinaryRule(left.kind);
    if (owner && (prior || structural(left.kind))) {
        const auto assignment = [](Kind k) {
            return k == Kind::Assignment || k == Kind::Increment;
        };
        const auto standalone = [](Kind k) {
            return k == Kind::Uninitialized || k == Kind::Type;
        };
        const Rule rule = standalone(left.kind) ? Rule::Declaration : *owner;
        if (config.enabled(rule)) {
            bool cuddle = false;
            if (prior && !standalone(left.kind) && !standalone(right.kind)) {
                if (assignment(left.kind) && assignment(right.kind)) {
                    cuddle = config.assignmentMode != AssignmentMode::Related ||
                             touches(left, right.reads) || touches(left, right.writes) ||
                             touches(left, right.definitions);
                } else {
                    const bool exclusive = config.assignmentMode == AssignmentMode::Exclusive ||
                                           config.enabled(Rule::AssignmentExclusive);
                    const bool mixed = (assignment(left.kind) && right.kind == Kind::Initialized) ||
                                       (assignment(right.kind) && left.kind == Kind::Initialized);
                    cuddle = !(exclusive && mixed) && related(left, right);
                    if (!cuddle && !(exclusive && mixed) && (left.dependent || right.dependent))
                        return decision(gap, Action::Preserve, rule,
                                        "dependent statement relationship");
                }
            }
            return decision(gap, cuddle ? Action::Cuddle : Action::Separate, rule,
                            cuddle ? "related or compatible statements" : "distinct statements");
        }
    }
    if (config.enabled(Rule::ExcessWhitespace) && gap.emptyLines > config.maxEmptyLines)
        return {gap, Action::Normalize, Rule::ExcessWhitespace, config.maxEmptyLines,
                "empty lines exceed limit"};
    return decision(gap, Action::Preserve, Rule::ExcessWhitespace, "no applicable constraint");
}

void applyGroupLimit(const Block &block, std::vector<Decision> &decisions, const Config &config) {
    const auto limit = config.cuddleMaxStatements;
    if (!config.enabled(Rule::CuddleLimit) || limit == 0)
        return;

    for (std::size_t trigger = 1; trigger < block.statements.size(); ++trigger) {
        const auto &control = block.statements[trigger];
        if (!controlRule(control.kind) || decisions[trigger].action != Action::Cuddle)
            continue;
        const bool error = decisions[trigger].rule == Rule::ErrorCheck;
        std::size_t first = trigger;
        while (first != 0 && decisions[first].action == Action::Cuddle) {
            const auto &previous = block.statements[first - 1];
            if (!ordinaryRule(previous.kind) ||
                (!qualifies(previous, control, config) && !(error && first == trigger)))
                break;
            --first;
        }
        if (trigger - first > limit) {
            const auto split =
                config.enabled(Rule::CuddleGroup) && !error ? trigger : trigger - limit;
            decisions[split] =
                decision(block.boundaries[split], Action::Separate, Rule::CuddleLimit,
                         "control predecessor group exceeds limit");
        }
        if (first != 0 && first != trigger && decisions[first].action == Action::Cuddle)
            decisions[first] =
                decision(block.boundaries[first], Action::Separate, Rule::CuddleLimit,
                         "earlier predecessor is outside the group");
    }
}

} // namespace

llvm::Expected<AnalysisResult> analyze(const AnalysisInput &input, const Config &) {
    AnalysisResult result{input.blocks, input.storagePaths};
    for (auto &block : result.blocks) {
        if (block.statements.empty())
            continue;
        if (block.boundaries.size() != block.statements.size() + 1)
            return llvm::createStringError("block boundary count does not match statement count");
        for (std::size_t index = 0; index < block.statements.size(); ++index) {
            auto &s = block.statements[index];
            const auto &before = block.boundaries[index];
            const auto &after = block.boundaries[index + 1];
            if (before.file != s.file || after.file != s.file ||
                before.gap.begin > before.gap.end || after.gap.begin > after.gap.end ||
                before.gap.end != s.bytes.begin || s.bytes.begin >= s.bytes.end ||
                s.bytes.end != after.gap.begin)
                return llvm::createStringError("invalid statement extent in file %u at byte %zu",
                                               s.file, s.bytes.begin);
            for (auto *set : {&s.reads, &s.writes, &s.definitions, &s.receivers,
                              &s.localInputReceivers, &s.header, &s.firstBody, &s.wholeBody}) {
                std::sort(set->begin(), set->end());
                set->erase(std::unique(set->begin(), set->end()), set->end());
            }
        }
    }
    return result;
}

llvm::Expected<std::vector<Decision>> plan(const AnalysisResult &result, const Config &config) {
    std::vector<Decision> output;
    for (const auto &block : result.blocks) {
        if (block.statements.empty())
            continue;
        if (block.boundaries.size() != block.statements.size() + 1)
            return llvm::createStringError("block boundary count does not match statement count");
        std::vector<Decision> local;
        local.reserve(block.boundaries.size());
        for (std::size_t i = 0; i < block.boundaries.size(); ++i) {
            const bool leading = i == 0;
            if (!leading && i != block.statements.size()) {
                local.push_back(pairDecision(block, i, config));
                continue;
            }
            const auto &edge = block.boundaries[i];
            const auto rule = leading ? Rule::LeadingWhitespace : Rule::TrailingWhitespace;
            const auto &statement = leading ? block.statements.front() : block.statements.back();
            const auto action = edge.protectedGap || barrier(statement) ? Action::Protected
                                : config.enabled(rule)                  ? Action::Cuddle
                                                                        : Action::Preserve;
            if (action == Action::Preserve && config.enabled(Rule::ExcessWhitespace) &&
                edge.emptyLines > config.maxEmptyLines) {
                local.push_back({edge, Action::Normalize, Rule::ExcessWhitespace,
                                 config.maxEmptyLines, "empty lines exceed limit"});
                continue;
            }
            local.push_back(decision(edge, action, rule, "block edge"));
        }
        applyGroupLimit(block, local, config);
        output.insert(output.end(), local.begin(), local.end());
    }
    std::stable_sort(output.begin(), output.end(), [](const Decision &a, const Decision &b) {
        return std::tie(a.boundary.file, a.boundary.gap, a.rule) <
               std::tie(b.boundary.file, b.boundary.gap, b.rule);
    });
    return output;
}

} // namespace wsl
