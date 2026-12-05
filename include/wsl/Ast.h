#pragma once

#include "wsl/Source.h"
#include "clang/Basic/SourceLocation.h"

namespace clang {
class ASTContext;
}

namespace wsl {

struct AstAnalysis {
    Source source;
    AnalysisInput input;
};

llvm::Expected<AstAnalysis> collectAst(clang::ASTContext &context, clang::FileID file,
                                       llvm::StringRef path, const Config &config,
                                       const std::vector<PPMark> &marks);

} // namespace wsl
