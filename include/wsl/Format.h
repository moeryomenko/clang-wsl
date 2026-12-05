#pragma once

#include "wsl/Rewrite.h"

namespace wsl {

enum class Mode { Full, WslOnly, ClangFormatOnly };

struct Compilation {
    std::string directory;
    std::vector<std::string> arguments;
};

struct FormatOptions {
    Config config;
    Mode mode = Mode::Full;
    std::string style = "file";
    std::vector<Extent> ranges;
    bool fallbackWslOnly = false;
    bool reparse = false;
};

struct Explanation {
    Rule rule;
    std::size_t offset;
    unsigned actual, expected;
    std::string reason;
    bool operator==(const Explanation &) const = default;
};

struct FormatResult {
    std::string text;
    clang::tooling::Replacements replacements;
    std::vector<Explanation> explanations;
    std::vector<std::string> notices;
};

llvm::Expected<FormatResult> formatFile(llvm::StringRef path, llvm::StringRef text,
                                        const Compilation &command, const FormatOptions &options);
llvm::StringRef compilerPath();
llvm::StringRef versionMetadata();

} // namespace wsl
