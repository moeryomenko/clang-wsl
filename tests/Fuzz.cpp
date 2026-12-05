#include "wsl/Format.h"

#include "llvm/Support/Path.h"
#include "llvm/Support/FileSystem.h"

#include <cstdlib>

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t *data, std::size_t size) {
    clang::LangOptions lang;
    lang.CPlusPlus = true;
    const llvm::StringRef raw(reinterpret_cast<const char *>(data), size);
    auto malformed = wsl::inventory(1, "fuzz.cpp", raw, lang, {});
    if (auto same = wsl::validateTokens(malformed, raw, lang))
        std::abort();

    constexpr llvm::StringLiteral spaces(" \t\n\n");
    std::string source = "int f(int x) {";
    constexpr std::string_view statements[] = {"x++;", "x *= 2;", "if (x) { --x; }", "return x;",
                                               "}"};
    std::size_t i = 0;
    for (auto statement : statements) {
        const auto count = i < size ? data[i++] % 12 : 1;
        for (int j = 0; j < count; ++j)
            source += spaces[i < size ? data[i++] % spaces.size() : 2];
        source += statement;
    }
    llvm::SmallString<256> cwd;
    if (llvm::sys::fs::current_path(cwd))
        std::abort();
    llvm::SmallString<256> path(cwd);
    llvm::sys::path::append(path, "clang-wsl-fuzz-input.cpp");
    const wsl::Compilation compile{cwd.str().str(),
                                   {wsl::compilerPath().str(), "-std=c++20", path.str().str()}};
    wsl::FormatOptions opts;
    opts.reparse = true;
    for (const auto mode : {wsl::Mode::WslOnly, wsl::Mode::Full}) {
        opts.mode = mode;
        auto first = wsl::formatFile(path, source, compile, opts);
        if (!first) {
            llvm::errs() << llvm::toString(first.takeError()) << '\n';
            std::abort();
        }
        auto second = wsl::formatFile(path, first->text, compile, opts);
        if (!second) {
            llvm::errs() << llvm::toString(second.takeError()) << '\n';
            std::abort();
        }
        if (second->text != first->text)
            std::abort();
    }
    return 0;
}
