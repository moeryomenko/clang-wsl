#include "wsl/Source.h"

#include "llvm/ADT/StringExtras.h"
#include "clang/Basic/SourceManager.h"
#include "clang/Lex/Lexer.h"
#include "clang/Lex/PPCallbacks.h"
#include "llvm/Support/GlobPattern.h"

#include <algorithm>

namespace wsl {
namespace {

std::vector<SourceToken> lex(llvm::StringRef text, const clang::LangOptions &lang) {
    std::vector<SourceToken> tokens;
    const auto *start = text.data();
    clang::Lexer lexer(clang::SourceLocation::getFromRawEncoding(1), lang, start, start,
                       text.end());
    lexer.SetCommentRetentionState(true);
    clang::Token token;
    do {
        lexer.LexFromRawLexer(token);
        if (!token.is(clang::tok::eof)) {
            const std::size_t offset = token.getLocation().getRawEncoding() - 1;
            tokens.push_back(
                {{offset, offset + token.getLength()}, token.getKind(), token.isAtStartOfLine()});
        }
    } while (!token.is(clang::tok::eof));
    return tokens;
}

llvm::StringRef slice(llvm::StringRef text, Extent bytes) {
    return text.slice(bytes.begin, bytes.end);
}

Extent line(const Source &source, std::size_t index) {
    if (index >= source.lineStarts.size())
        return {source.text.size(), source.text.size()};
    const auto end =
        index + 1 == source.lineStarts.size() ? source.text.size() : source.lineStarts[index + 1];
    return {source.lineStarts[index], end};
}

bool marker(llvm::StringRef comment, llvm::StringRef name) {
    return comment == name || comment.starts_with((name + ":").str());
}

std::optional<llvm::StringRef> suppression(llvm::StringRef comment, llvm::StringRef name) {
    const auto at = comment.find(name);
    if (at == llvm::StringRef::npos)
        return {};
    auto rest = comment.drop_front(at + name.size());
    if (!rest.empty() && (llvm::isAlnum(rest.front()) || rest.front() == '_'))
        return {};
    if (!rest.consume_front("("))
        return llvm::StringRef{};
    const auto end = rest.find(')');
    if (end == llvm::StringRef::npos)
        return llvm::StringRef{};
    const auto selectors = rest.take_front(end);
    rest = selectors;
    bool selected = false;
    while (!rest.empty()) {
        auto [glob, remaining] = rest.split(',');
        glob = glob.trim();
        if (!glob.empty() && !glob.starts_with("-")) {
            auto parsed = llvm::GlobPattern::create(glob);
            if (parsed)
                selected |= parsed->match("wsl-style");
            else
                llvm::consumeError(parsed.takeError());
        }
        rest = remaining;
    }
    if (selected)
        return selectors;
    return {};
}

class ProtectionCallbacks final : public clang::PPCallbacks {
  public:
    ProtectionCallbacks(const clang::SourceManager &sources, const clang::LangOptions &lang,
                        std::vector<PPMark> &marks)
        : sources(sources), lang(lang), marks(marks) {
    }

    void MacroExpands(const clang::Token &name, const clang::MacroDefinition &,
                      clang::SourceRange range, const clang::MacroArgs *) override {
        const auto *identifier = name.getIdentifierInfo();
        add(sources.getExpansionRange(range), identifier && identifier->isStr("__LINE__"), true);
    }

    void SourceRangeSkipped(clang::SourceRange range, clang::SourceLocation) override {
        add(clang::CharSourceRange::getTokenRange(range));
    }

  private:
    void add(clang::CharSourceRange range, bool lineSensitive = false, bool macro = false) {
        const auto begin = range.getBegin();
        auto end = range.getEnd();
        if (!begin.isFileID() || !end.isFileID())
            return;
        if (range.isTokenRange())
            end = clang::Lexer::getLocForEndOfToken(end, 0, sources, lang);
        if (begin.isInvalid() || end.isInvalid())
            return;
        const auto [file, start] = sources.getDecomposedLoc(begin);
        const auto [endFile, finish] = sources.getDecomposedLoc(end);
        if (file == endFile && start <= finish)
            marks.push_back({file.getHashValue(), {start, finish}, lineSensitive, macro});
    }

    const clang::SourceManager &sources;
    const clang::LangOptions &lang;
    std::vector<PPMark> &marks;
};

} // namespace

std::size_t Source::lineAt(std::size_t offset) const {
    return static_cast<std::size_t>(std::upper_bound(lineStarts.begin(), lineStarts.end(), offset) -
                                    lineStarts.begin() - 1);
}

bool overlaps(Extent left, Extent right) {
    if (left.begin == left.end)
        return right.begin <= left.begin && left.begin <= right.end;
    if (right.begin == right.end)
        return left.begin <= right.begin && right.begin <= left.end;
    return left.begin < right.end && right.begin < left.end;
}

bool allowed(Extent edit, const std::vector<Extent> &ranges) {
    return ranges.empty() || llvm::any_of(ranges, [&](Extent range) {
               return range.begin <= edit.begin && edit.end <= range.end;
           });
}

bool whitespace(llvm::StringRef text) {
    return llvm::all_of(text, [](char c) {
        return c == ' ' || c == '\t' || c == '\v' || c == '\f' || c == '\r' || c == '\n';
    });
}

bool Source::protectedGap(Extent gap) const {
    const auto it = std::lower_bound(protection.begin(), protection.end(), gap.begin,
                                     [](Extent mark, std::size_t start) {
                                         return mark.end < start;
                                     });
    if (it == protection.end())
        return false;
    if (overlaps(*it, gap))
        return true;
    const auto next = std::next(it);
    return next != protection.end() && overlaps(*next, gap);
}

void Source::normalizeProtection() {
    std::sort(protection.begin(), protection.end());
    std::vector<Extent> merged;
    for (Extent mark : protection) {
        if (!merged.empty() && mark.begin <= merged.back().end)
            merged.back().end = std::max(mark.end, merged.back().end);
        else
            merged.push_back(mark);
    }
    protection = std::move(merged);
}

Boundary Source::boundary(Extent gap) const {
    Boundary result;
    result.file = id;
    result.gap = gap;
    if (gap.begin > gap.end || gap.end > text.size()) {
        result.protectedGap = true;
        return result;
    }
    const auto bytes = slice(text, gap);
    const auto newlineCount = bytes.count('\n');
    result.sameLine = newlineCount == 0;
    result.emptyLines = newlineCount == 0 ? 0 : newlineCount - 1;
    result.protectedGap = !whitespace(bytes) || protectedGap(gap);
    return result;
}

Source inventory(FileId id, llvm::StringRef path, llvm::StringRef text,
                 const clang::LangOptions &lang, const Config &config) {
    Source result;
    result.id = id;
    result.path = path.str();
    result.text = text.str();
    text = result.text;
    result.tokens = lex(text, lang);
    result.lineStarts.push_back(0);
    bool lf = false, crlf = false, bareCr = false;
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '\n') {
            result.lineStarts.push_back(i + 1);
            if (i != 0 && text[i - 1] == '\r')
                crlf = true;
            else
                lf = true;
        } else if (text[i] == '\r' && (i + 1 == text.size() || text[i + 1] != '\n')) {
            bareCr = true;
            result.lineStarts.push_back(i + 1);
        }
    }
    result.crlf = crlf && !lf && !bareCr;
    result.mixedLineEndings = bareCr || (crlf && lf);
    if (result.mixedLineEndings)
        result.protection.push_back({0, text.size()});
    if (text.starts_with("\xef\xbb\xbf"))
        result.protection.push_back({0, 3});
    for (std::size_t i = 0; i < result.lineStarts.size(); ++i) {
        const auto extent = line(result, i);
        const auto body = slice(text, extent).rtrim("\r\n").rtrim(" \t");
        if (body.ends_with("\\") || body.ends_with("?"
                                                   "?/"))
            result.protection.push_back({extent.begin, line(result, i + 1).end});
    }

    std::optional<std::size_t> wslOff, formatOff;
    std::vector<std::pair<std::size_t, llvm::StringRef>> suppressed;
    bool lineSensitive = false;
    bool generated = false;
    for (const auto &token : result.tokens) {
        llvm::StringRef spelling = slice(text, token.bytes);
        const auto startLine = result.lineAt(token.bytes.begin);
        if (token.kind == clang::tok::comment) {
            result.protection.push_back(token.bytes);
            if (spelling.consume_front("/*"))
                spelling.consume_back("*/");
            else
                spelling.consume_front("//");
            spelling = spelling.trim();
            generated |= spelling.starts_with("@generated") ||
                         (spelling.contains("Code generated") && spelling.contains("DO NOT EDIT"));
            if (marker(spelling, "wsl-off") && !wslOff)
                wslOff = token.bytes.begin;
            if (marker(spelling, "wsl-on") && wslOff) {
                result.protection.push_back({*wslOff, token.bytes.end});
                wslOff.reset();
            }
            if (marker(spelling, "clang-format off") && !formatOff)
                formatOff = token.bytes.begin;
            if (marker(spelling, "clang-format on") && formatOff) {
                result.protection.push_back({*formatOff, token.bytes.end});
                formatOff.reset();
            }
            if (auto begin = suppression(spelling, "NOLINTBEGIN"))
                suppressed.emplace_back(line(result, startLine).begin, *begin);
            if (auto end = suppression(spelling, "NOLINTEND");
                end && !suppressed.empty() && suppressed.back().second == *end) {
                result.protection.push_back({suppressed.back().first, line(result, startLine).end});
                suppressed.pop_back();
            }
            if (suppression(spelling, "NOLINTNEXTLINE"))
                result.protection.push_back(line(result, result.lineAt(token.bytes.end - 1) + 1));
            if (suppression(spelling, "NOLINT"))
                result.protection.push_back(line(result, startLine));
        } else if (token.kind == clang::tok::hash) {
            auto extent = line(result, startLine);
            auto before = text.slice(extent.begin, token.bytes.begin);
            if (extent.begin == 0)
                before.consume_front("\xef\xbb\xbf");
            if (token.startOfLine || whitespace(before)) {
                if (extent.begin > 0) {
                    --extent.begin;
                    if (extent.begin > 0 && text[extent.begin - 1] == '\r')
                        --extent.begin;
                }
                result.protection.push_back(extent);
                auto after = text.slice(token.bytes.end, extent.end).ltrim();
                lineSensitive |= (after.starts_with("line") &&
                                  (after.size() == 4 || !llvm::isAlnum(after[4]))) ||
                                 (!after.empty() && llvm::isDigit(after.front()));
            }
        } else {
            lineSensitive |= spelling == "__LINE__" || spelling == "__builtin_LINE" ||
                             spelling == "source_location";
        }
    }
    for (const auto &start : {wslOff, formatOff})
        if (start)
            result.protection.push_back({*start, text.size()});
    for (const auto &suppression : suppressed)
        result.protection.push_back({suppression.first, text.size()});
    if ((generated && !config.includeGenerated) ||
        (lineSensitive && config.protectLineSensitiveCode))
        result.protection.push_back({0, text.size()});
    result.normalizeProtection();
    return result;
}

llvm::Error validateTokens(const Source &original, llvm::StringRef candidate,
                           const clang::LangOptions &lang) {
    // The raw lexer requires a sentinel byte following the source.
    const std::string owned = candidate.str();
    const auto tokens = lex(owned, lang);
    if (tokens.size() == original.tokens.size() &&
        std::equal(tokens.begin(), tokens.end(), original.tokens.begin(),
                   [&](const SourceToken &a, const SourceToken &b) {
                       return a.kind == b.kind &&
                              slice(owned, a.bytes) == slice(original.text, b.bytes);
                   }))
        return llvm::Error::success();
    return llvm::createStringError("%s: token or comment bytes changed", original.path.c_str());
}

std::unique_ptr<clang::PPCallbacks> collectProtection(const clang::SourceManager &sources,
                                                      const clang::LangOptions &lang,
                                                      std::vector<PPMark> &marks) {
    return std::make_unique<ProtectionCallbacks>(sources, lang, marks);
}
} // namespace wsl
