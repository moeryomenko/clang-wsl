#pragma once

#include "wsl/Core.h"
#include "clang/Basic/LangOptions.h"
#include "clang/Basic/TokenKinds.h"
#include "llvm/ADT/StringRef.h"

namespace clang {
class PPCallbacks;
class SourceManager;
}

namespace wsl {

struct SourceToken {
    Extent bytes;
    clang::tok::TokenKind kind;
    bool startOfLine = false;
};

struct Source {
    FileId id = 0;
    std::string path;
    std::string text;
    std::vector<SourceToken> tokens;
    std::vector<std::size_t> lineStarts;
    std::vector<Extent> protection;
    bool mixedLineEndings = false;
    bool crlf = false;

    std::size_t lineAt(std::size_t offset) const;
    bool protectedGap(Extent gap) const;
    void normalizeProtection();
    Boundary boundary(Extent gap) const;
};

Source inventory(FileId id, llvm::StringRef path, llvm::StringRef text,
                 const clang::LangOptions &lang, const Config &config);
bool overlaps(Extent left, Extent right);
bool allowed(Extent edit, const std::vector<Extent> &ranges);
bool whitespace(llvm::StringRef text);
llvm::Error validateTokens(const Source &original, llvm::StringRef candidate,
                           const clang::LangOptions &lang);

struct PPMark {
    unsigned file = 0;
    Extent bytes;
    bool lineSensitive = false;
    bool macro = false;
};

std::unique_ptr<clang::PPCallbacks> collectProtection(const clang::SourceManager &sources,
                                                      const clang::LangOptions &lang,
                                                      std::vector<PPMark> &marks);

} // namespace wsl
