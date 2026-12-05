#include "wsl/Rewrite.h"

#include <cstdlib>
#include <source_location>

namespace {

using namespace wsl;

void check(bool condition, std::source_location location = std::source_location::current()) {
    if (!condition) {
        llvm::errs() << location.file_name() << ':' << location.line() << ": check failed\n";
        std::exit(1);
    }
}

void rewrites() {
    clang::LangOptions lang;
    auto source =
        inventory(1, "test.cpp", "\xef\xbb\xbfvoid f() {\r\n\r\n\tcall();\r\n}", lang, {});
    const auto start = source.text.find("\r\n");
    const auto end = source.text.find("call");
    check(source.crlf && !source.mixedLineEndings);
    const auto gap = source.boundary({start, end});
    check(gap.emptyLines == 1 && !gap.sameLine && !gap.protectedGap);
    const Decision remove{gap, Action::Cuddle, Rule::LeadingWhitespace, 0, "test"};
    auto edits = buildEdits(source, {remove, remove});
    check(edits && edits->size() == 1);
    auto result = clang::tooling::applyAllReplacements(source.text, *edits);
    check(result && *result == "\xef\xbb\xbfvoid f() {\r\n\tcall();\r\n}");
    check(!validateTokens(source, *result, lang));

    auto outside = buildEdits(source, {remove}, {{start + 1, end}});
    check(outside && outside->empty());
    auto conflict = remove;
    conflict.expectedEmptyLines = 2;
    auto rejected = buildEdits(source, {remove, conflict});
    check(!rejected);
    llvm::consumeError(rejected.takeError());

    auto changed = validateTokens(source, "void f() { other(); }", lang);
    check(static_cast<bool>(changed));
    llvm::consumeError(std::move(changed));
}

void protects() {
    clang::LangOptions lang;
    lang.CPlusPlus = true;
    lang.CPlusPlus11 = true;
    for (const auto *text : {
             "void f() {\n// wsl-off\n\ncall();\n}",
             "void f() {\n// clang-format off\n\ncall();\n}",
             "void f() {\n\ncall(); // NOLINT(wsl-style)\n}",
             "void f() {\n// NOLINTNEXTLINE(wsl-*)\ncall();\n}",
             "void f() {\n// NOLINTBEGIN\ncall();\n// NOLINTEND\n}",
             "#line 100\nvoid f() {\n\ncall();\n}",
             "void f() {\n\ncall(__LINE__);\n}",
             "void f() {\r\n\ncall();\n}",
         }) {
        const auto src = inventory(1, "test.cpp", text, lang, {});
        const auto call = src.text.find("call");
        check(src.protectedGap({call - 1, call + 1}));
    }

    auto src = inventory(1, "test.cpp", "void f() {\ncall(); // NOLINT(other-check)\n}", lang, {});
    const auto call = src.text.find("call");
    check(!src.protectedGap({call - 1, call + 1}));
    check(src.boundary({src.text.find(';') + 1, src.text.find('}')}).protectedGap);

    src = inventory(1, "test.cpp", "auto s = R\"(// wsl-off\n__LINE__)\";\n\nvoid f() {}\n", lang,
                    {});
    check(src.protection.empty());
}

} // namespace

int main() {
    rewrites();
    protects();
}
