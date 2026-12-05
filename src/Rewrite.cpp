#include "wsl/Rewrite.h"

#include "llvm/ADT/StringRef.h"

#include <limits>
#include <map>

namespace wsl {
namespace {
llvm::Error safetyError(const Source &source, std::size_t offset, const char *reason) {
    return llvm::make_error<Failure>(Status::Safety, source.path, offset, reason);
}
} // namespace

llvm::Error validateReplacements(const Source &original,
                                 const clang::tooling::Replacements &changes,
                                 const std::vector<Extent> &ranges) {
    for (const auto &edit : changes) {
        const auto start = static_cast<std::size_t>(edit.getOffset());
        const auto length = static_cast<std::size_t>(edit.getLength());
        if (edit.getFilePath() != original.path || start > original.text.size() ||
            length > original.text.size() - start)
            return safetyError(original, start, "replacement does not belong to original buffer");
        const Extent bytes{start, start + length};
        if (original.protectedGap(bytes))
            return safetyError(original, start, "replacement touches protected source");
        if (!allowed(bytes, ranges))
            return safetyError(original, start, "replacement falls outside allowed ranges");
    }
    return llvm::Error::success();
}

llvm::Expected<clang::tooling::Replacements> buildEdits(const Source &source,
                                                        const std::vector<Decision> &decisions,
                                                        const std::vector<Extent> &ranges,
                                                        bool splitSameLine) {
    clang::tooling::Replacements changes;
    std::map<Extent, std::string> seen;
    std::optional<Extent> previous;
    const auto text = llvm::StringRef(source.text);
    for (const auto &decision : decisions) {
        const auto &boundary = decision.boundary;
        if (decision.action == Action::Preserve || decision.action == Action::Protected ||
            (boundary.sameLine && !splitSameLine) ||
            (!boundary.sameLine && boundary.emptyLines == decision.expectedEmptyLines))
            continue;
        const auto &gap = boundary.gap;
        if (boundary.file != source.id || gap.end > text.size() || gap.begin > gap.end ||
            gap.end > std::numeric_limits<unsigned>::max())
            return safetyError(source, gap.begin, "invalid whitespace gap");
        if (!allowed(gap, ranges))
            continue;
        const auto original = text.slice(gap.begin, gap.end);
        if (!whitespace(original) || source.protectedGap(gap))
            return safetyError(source, gap.begin,
                               "attempt to change a protected or non-whitespace gap");

        llvm::StringRef indent;
        if (boundary.sameLine) {
            if (!boundary.inlineIndent)
                continue;
            const auto start = source.lineStarts[source.lineAt(gap.begin)];
            if (*boundary.inlineIndent > gap.begin - start)
                return safetyError(source, gap.begin, "invalid same-line indentation");
            indent = text.substr(start, *boundary.inlineIndent);
        } else {
            indent = original.drop_front(original.rfind('\n') + 1);
        }

        std::string replacement;
        const auto newline = source.crlf ? "\r\n" : "\n";
        for (unsigned counter = 0; counter <= decision.expectedEmptyLines; ++counter)
            replacement += newline;
        replacement += indent;
        const auto [it, inserted] = seen.try_emplace(gap, replacement);
        if (!inserted) {
            if (it->second != replacement)
                return safetyError(source, gap.begin, "conflicting whitespace decisions");
            continue;
        }
    }

    for (const auto &[gap, replacement] : seen) {
        if (previous && overlaps(*previous, gap))
            return safetyError(source, gap.begin, "overlapping whitespace decisions");
        previous = gap;
        if (auto error = changes.add(clang::tooling::Replacement(
                source.path, static_cast<unsigned>(gap.begin),
                static_cast<unsigned>(gap.end - gap.begin), replacement)))
            return error;
    }
    return changes;
}
} // namespace wsl
